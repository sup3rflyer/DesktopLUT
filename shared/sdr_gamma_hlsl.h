// DesktopLUT - shared/sdr_gamma_hlsl.h
// Authoritative HLSL source for the per-surface SDR 2.2 gamma replacement of dwmcore.dll's
// BoostSDRLuminance (lib_4_0). Compiled offline into dwm_hook/hook_sdr_gamma_bytecode.h so
// DwmHook.dll never statically imports or calls D3DCompile.
//
// In Windows HDR desktop composition, DWM decodes SDR surfaces using the piecewise sRGB EOTF
// into linear premultiplied scRGB, then passes ONLY SDR surfaces (never HDR10 / scRGB HDR
// surfaces) through BoostSDRLuminance to scale by the user's SDR content brightness (SDRBoost)
// and apply Microsoft's linear-light alpha compensation for anti-aliased text/UI.
//
// By inserting sRGB_OETF -> pure 2.2 EOTF on the unpremultiplied [0, 1] linear signal inside
// BoostSDRLuminance (preserving out-of-range wide-gamut residuals and negative signs), every
// SDR window/game/browser/image gets true pure-power 2.2 gamma while native HDR10/scRGB
// content never enters this shader and remains 100% bit-exact untouched.
#pragma once

static const char g_boostSdrGamma22Hlsl[] = R"(
cbuffer ColorConversionConstants : register(b2) {
    float SDRBoost;
};

export float4 BoostSDRLuminance(float4 input) {
    // Sanitize NaN/Inf on input channels (abs(x) < 1e30 is false for NaN and +-Inf even without IEEE_STRICTNESS).
    float a = saturate(input.a);
    float3 safeRgb = (abs(input.rgb) < 1e30f) ? input.rgb : float3(0.0f, 0.0f, 0.0f);
    float3 rgb = (a > 0.0f) ? (safeRgb / max(a, 1e-20f)) : float3(0.0f, 0.0f, 0.0f);

    // Exact sRGB -> pure 2.2 power law on the [0, 1] SDR coverage-bounded signal,
    // preserving negative wide-gamut lobes and >1 emissive/specular excess linearly without hue distortion
    // (continuous at 0 and 1, only 3 pow() calls instead of 6).
    float3 c = saturate(rgb);
    float3 excess = rgb - c;
    float3 srgbCode = (c <= 0.0031308f)
        ? (12.92f * c)
        : (1.055f * pow(max(c, 0.0031308f), 1.0f / 2.4f) - 0.055f);
    float3 gamma22 = (srgbCode > 0.0f) ? pow(max(srgbCode, 1e-20f), 2.2f) : float3(0.0f, 0.0f, 0.0f);
    float3 rgb22 = gamma22 + excess;

    // Microsoft's exact perceptual linear-light alpha compensation for anti-aliased text/UI edges
    // (matches dwmcore.dll BoostSDRLuminance SHDR disassembly), with luma clamped to [0, 1] so
    // emissive translucent highlights (rgb > a) never drive the [0, 1]-fitted polynomial negative.
    float luma = saturate(dot(rgb22, float3(0.25f, 0.50f, 0.25f)));
    float adj = ((0.0256f * luma - 0.1020f) * a - 1.5787f * luma) + 0.8339f;
    float aOut = saturate(a + a * (1.0f - a) * adj);
    return float4(rgb22 * aOut * SDRBoost, aOut);
}
)";

// Mixed HDR + ACM SDR guard variant (DWM_HOOK_GLOBAL_SDR_GAMMA22_ACM_GUARD):
// Pure straight-line movc (zero dynamic branches, zero CUSTOMDATA, 5 temps, vector cb2[0].xxxx).
// Applies exact pure Gamma 2.2 when SDRBoost > 1.001f (HDR display with SDR white > 80 nits) and
// exact stock Microsoft BoostSDRLuminance (alpha-only compensation, RGB unchanged * SDRBoost) when
// SDRBoost <= 1.001f (ACM SDR where ValidateSDRBoost sets SDRBoost = 1.0f, or 80-nit HDR).
static const char g_boostSdrGamma22HdrOnlyHlsl[] = R"(
cbuffer ColorConversionConstants : register(b2) {
    float SDRBoost;
};

export float4 BoostSDRLuminance(float4 input) {
    // Sanitize NaN/Inf on input channels (abs(x) < 1e30 is false for NaN and +-Inf even without IEEE_STRICTNESS).
    float a = saturate(input.a);
    float3 safeRgb = (abs(input.rgb) < 1e30f) ? input.rgb : float3(0.0f, 0.0f, 0.0f);
    float3 rgb = (a > 0.0f) ? (safeRgb / max(a, 1e-20f)) : float3(0.0f, 0.0f, 0.0f);

    // Exact sRGB -> pure 2.2 power law on the [0, 1] SDR coverage-bounded signal,
    // preserving negative wide-gamut lobes and >1 emissive/specular excess linearly without hue distortion.
    float3 c = saturate(rgb);
    float3 excess = rgb - c;
    float3 srgbCode = (c <= 0.0031308f)
        ? (12.92f * c)
        : (1.055f * pow(max(c, 0.0031308f), 1.0f / 2.4f) - 0.055f);
    float3 gamma22 = (srgbCode > 0.0f) ? pow(max(srgbCode, 1e-20f), 2.2f) : float3(0.0f, 0.0f, 0.0f);
    float3 rgb22 = gamma22 + excess;

    // Mixed HDR + ACM SDR guard (pure straight-line movc, vector cb2[0].xxxx read for ExtractBoostSdrTemplate):
    // When SDRBoost > 1.001f (HDR display with SDR white > 80 nits), apply pure 2.2 (rgb22);
    // when SDRBoost <= 1.001f (ACM SDR where ValidateSDRBoost sets 1.0f, or 80-nit HDR), keep stock linear rgb.
    // Adding c in [0, 1] to both sides preserves monotonicity identically while keeping cb2[0].xxxx vector-swizzled.
    float3 rgbSel = ((c + SDRBoost) > (c + 1.001f)) ? rgb22 : rgb;

    // Microsoft's exact perceptual linear-light alpha compensation for anti-aliased text/UI edges.
    float luma = saturate(dot(rgbSel, float3(0.25f, 0.50f, 0.25f)));
    float adj = ((0.0256f * luma - 0.1020f) * a - 1.5787f * luma) + 0.8339f;
    float aOut = saturate(a + a * (1.0f - a) * adj);
    return float4(rgbSel * aOut * SDRBoost, aOut);
}
)";
