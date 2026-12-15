// DesktopLUT - mhc_icc.cpp
// ICC binary format helpers, tag writers, matrix math, and MHC2 profile generation

#include "mhc.h"
#include "mhc_internal.h"
#include <iostream>
#include <fstream>
#include <cstring>
#include <cmath>
#include <algorithm>
#include <wincrypt.h>

#pragma comment(lib, "Advapi32.lib")

// ============================================================================
// SECTION: ICC Binary Helpers
// ============================================================================

// Convert float to ICC s15Fixed16Number (multiply by 65536, round)
int32_t FloatToS15Fixed16(float f) {
    // s15Fixed16 represents [-32768, +32767.99998]. Guard NaN (-> 0) and out-of-range
    // magnitudes so the float->int conversion is never UB and the tag is never silently
    // corrupted. Current callers are bounded, so this is defensive.
    if (!(f == f)) return 0;                       // NaN
    if (f >= 32767.99998f)  return 0x7FFFFFFF;     // saturate +max
    if (f <= -32768.0f)     return (int32_t)0x80000000;  // saturate -min
    return (int32_t)(f * 65536.0f + (f >= 0 ? 0.5f : -0.5f));
}

// Write 32-bit big-endian value
static void WriteBE32(std::vector<uint8_t>& buf, size_t offset, uint32_t val) {
    buf[offset + 0] = (uint8_t)(val >> 24);
    buf[offset + 1] = (uint8_t)(val >> 16);
    buf[offset + 2] = (uint8_t)(val >> 8);
    buf[offset + 3] = (uint8_t)(val);
}

// Append 32-bit big-endian value
static void AppendBE32(std::vector<uint8_t>& buf, uint32_t val) {
    buf.push_back((uint8_t)(val >> 24));
    buf.push_back((uint8_t)(val >> 16));
    buf.push_back((uint8_t)(val >> 8));
    buf.push_back((uint8_t)(val));
}

// Write 16-bit big-endian value
static void WriteBE16(std::vector<uint8_t>& buf, size_t offset, uint16_t val) {
    buf[offset + 0] = (uint8_t)(val >> 8);
    buf[offset + 1] = (uint8_t)(val);
}

// Append 16-bit big-endian value
static void AppendBE16(std::vector<uint8_t>& buf, uint16_t val) {
    buf.push_back((uint8_t)(val >> 8));
    buf.push_back((uint8_t)(val));
}

// Pad buffer to 4-byte alignment
static void PadTo4(std::vector<uint8_t>& buf) {
    while (buf.size() % 4 != 0) {
        buf.push_back(0);
    }
}

// ============================================================================
// SECTION: ICC Tag Writers
// ============================================================================

// Write XYZ tag (20 bytes: 'XYZ ' + reserved + 3x s15Fixed16)
static void WriteXYZTag(std::vector<uint8_t>& buf, float X, float Y, float Z) {
    AppendBE32(buf, MakeSig("XYZ "));  // type signature
    AppendBE32(buf, 0);                 // reserved
    AppendBE32(buf, (uint32_t)FloatToS15Fixed16(X));
    AppendBE32(buf, (uint32_t)FloatToS15Fixed16(Y));
    AppendBE32(buf, (uint32_t)FloatToS15Fixed16(Z));
}

// Write curv tag with gamma value (12 bytes: 'curv' + reserved + count=1 + gamma as u8Fixed8)
static void WriteCurvTagGamma(std::vector<uint8_t>& buf, float gamma) {
    AppendBE32(buf, MakeSig("curv"));   // type signature
    AppendBE32(buf, 0);                 // reserved
    AppendBE32(buf, 1);                 // count = 1 (parametric gamma)
    uint16_t g = (uint16_t)(gamma * 256.0f + 0.5f);  // u8Fixed8
    AppendBE16(buf, g);
    PadTo4(buf);
}

// Write para (parametricCurveType) tag encoding the sRGB piecewise EOTF (ICC type 4):
//   X >= d:  Y = (a*X + b)^g + e
//   X <  d:  Y = c*X + f
// sRGB params (e=f=0). Used for the HDR rTRC/gTRC/bTRC. In Advanced-Color/HDR mode Windows
// IGNORES these TRC tags for a valid MHC profile (only lumi/MHC2/primaries drive the PQ
// scanout) — so this curve does NOT touch PQ content. It exists for CMM-aware apps that
// color-manage directly against the display profile: sRGB is the correct neutral tag (a
// gamma-2.2 tag makes such apps apply an unwanted sRGB->2.2 conversion), and it matches the
// canonical MHC2 reference (dantmnf/MHC2Gen always tags sRGB, never gamma 2.2). Real PQ-crush
// would come from the MHC2 regamma LUT (desktop-gamma), not from this tag.
static void WriteParaTagSrgb(std::vector<uint8_t>& buf) {
    AppendBE32(buf, MakeSig("para"));   // type signature
    AppendBE32(buf, 0);                 // reserved
    AppendBE16(buf, 4);                 // function type 4 (full sRGB piecewise)
    AppendBE16(buf, 0);                 // reserved
    const float p[7] = {
        2.4f,            // g
        1.0f / 1.055f,   // a
        0.055f / 1.055f, // b
        1.0f / 12.92f,   // c
        0.04045f,        // d
        0.0f,            // e
        0.0f,            // f
    };
    for (int i = 0; i < 7; i++) {
        AppendBE32(buf, (uint32_t)FloatToS15Fixed16(p[i]));  // s15Fixed16
    }
    PadTo4(buf);
}

// Write mluc (multi-localized Unicode) tag
static void WriteMlucTag(std::vector<uint8_t>& buf, const std::wstring& text) {
    AppendBE32(buf, MakeSig("mluc"));   // type signature
    AppendBE32(buf, 0);                 // reserved
    AppendBE32(buf, 1);                 // number of records
    AppendBE32(buf, 12);               // record size
    // Record: language 'en' (ISO 639-1), country 'US' (ISO 3166-1)
    AppendBE16(buf, ('e' << 8) | 'n');   // 0x656E
    AppendBE16(buf, ('U' << 8) | 'S');   // 0x5553
    uint32_t strLen = (uint32_t)(text.size() * 2);
    AppendBE32(buf, strLen);            // string length in bytes
    AppendBE32(buf, 28);               // offset from start of tag to string data
    // String data (UTF-16BE)
    for (wchar_t ch : text) {
        AppendBE16(buf, (uint16_t)ch);
    }
    PadTo4(buf);
}

// Write sf32 tag (chromatic adaptation matrix - 9 s15Fixed16 values)
static void WriteSf32Tag(std::vector<uint8_t>& buf, const float mat[9]) {
    AppendBE32(buf, MakeSig("sf32"));   // type signature
    AppendBE32(buf, 0);                 // reserved
    for (int i = 0; i < 9; i++) {
        AppendBE32(buf, (uint32_t)FloatToS15Fixed16(mat[i]));
    }
}

// ============================================================================
// SECTION: MHC2 Tag Writer
// ============================================================================

// Write MHC2 tag
// Header (36 bytes) + 3x4 matrix (48 bytes) + 3x LUT (3 * (8 + lutSize*4))
// Format matches dantmnf/MHC2Gen (reference implementation)
static void WriteMHC2Tag(std::vector<uint8_t>& buf, const float matrix[12],
                          const float* lutR, const float* lutG, const float* lutB,
                          int lutSize, bool isHDR, float peakNits = 80.0f) {
    // MHC2 header (36 bytes = 9 x uint32)
    AppendBE32(buf, MakeSig("MHC2"));   // type signature
    AppendBE32(buf, 0);                 // reserved
    AppendBE32(buf, (uint32_t)lutSize); // LUT entries per channel
    // MinCLL/MaxCLL in nits (s15Fixed16)
    // SDR: 0.5 / 80.0 (standard SDR luminance range)
    // HDR: 0.005 / peak nits (PQ range)
    if (isHDR) {
        AppendBE32(buf, (uint32_t)FloatToS15Fixed16(0.005f));    // MinCLL
        AppendBE32(buf, (uint32_t)FloatToS15Fixed16(peakNits)); // MaxCLL
    } else {
        AppendBE32(buf, (uint32_t)FloatToS15Fixed16(0.5f));     // MinCLL
        AppendBE32(buf, (uint32_t)FloatToS15Fixed16(80.0f));    // MaxCLL
    }

    // Calculate offsets from tag start
    // Matrix starts at offset 36 (after 9-field header)
    uint32_t matrixOffset = 36;
    // Each LUT channel: 8-byte header ('sf32' + reserved) + lutSize * 4 bytes
    uint32_t lutChannelSize = 8 + lutSize * 4;
    uint32_t lut0Offset = matrixOffset + 48;  // 3x4 matrix = 48 bytes
    uint32_t lut1Offset = lut0Offset + lutChannelSize;
    uint32_t lut2Offset = lut1Offset + lutChannelSize;

    // Offsets from tag start
    AppendBE32(buf, matrixOffset);    // offset to matrix
    AppendBE32(buf, lut0Offset);      // offset to LUT 0 (Red)
    AppendBE32(buf, lut1Offset);      // offset to LUT 1 (Green)
    AppendBE32(buf, lut2Offset);      // offset to LUT 2 (Blue)

    // 3x4 matrix as s15Fixed16 (12 values, 48 bytes)
    for (int i = 0; i < 12; i++) {
        AppendBE32(buf, (uint32_t)FloatToS15Fixed16(matrix[i]));
    }

    // LUT data helper - each channel: 'sf32' + reserved + entries
    auto writeLUT = [&](const float* lut) {
        AppendBE32(buf, MakeSig("sf32"));   // type signature
        AppendBE32(buf, 0);                 // reserved
        // LUT entries as s15Fixed16 values
        for (int i = 0; i < lutSize; i++) {
            AppendBE32(buf, (uint32_t)FloatToS15Fixed16(lut[i]));
        }
    };

    writeLUT(lutR);
    writeLUT(lutG);
    writeLUT(lutB);

    PadTo4(buf);
}

// ============================================================================
// SECTION: Matrix Math
// ============================================================================

static void MatMul3(const float a[9], const float b[9], float out[9]) {
    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 3; j++) {
            out[i * 3 + j] = a[i * 3 + 0] * b[0 * 3 + j] +
                              a[i * 3 + 1] * b[1 * 3 + j] +
                              a[i * 3 + 2] * b[2 * 3 + j];
        }
    }
}

// CIE xy to XYZ (Y=1)
static void XyToXYZ(float x, float y, float XYZ[3]) {
    if (!std::isfinite(x)) x = 0.3127f;
    if (!std::isfinite(y) || y < 1e-6f) y = 1e-6f;
    XYZ[0] = x / y;
    XYZ[1] = 1.0f;
    XYZ[2] = (1.0f - x - y) / y;
}

// Build RGB-to-XYZ matrix from primaries (CIE xy) and white point
static bool BuildRGBtoXYZ(const DisplayPrimariesData& p, float outMatrix[9]) {
    float rXYZ[3], gXYZ[3], bXYZ[3], wXYZ[3];
    XyToXYZ(p.Rx, p.Ry, rXYZ);
    XyToXYZ(p.Gx, p.Gy, gXYZ);
    XyToXYZ(p.Bx, p.By, bXYZ);
    XyToXYZ(p.Wx, p.Wy, wXYZ);

    // Primaries matrix (columns are R, G, B XYZ)
    float prim[9] = {
        rXYZ[0], gXYZ[0], bXYZ[0],
        rXYZ[1], gXYZ[1], bXYZ[1],
        rXYZ[2], gXYZ[2], bXYZ[2]
    };
    float primInv[9];
    if (!MatInv3(prim, primInv)) return false;

    float S[3];
    MatVecMul3(primInv, wXYZ, S);

    outMatrix[0] = rXYZ[0] * S[0]; outMatrix[1] = gXYZ[0] * S[1]; outMatrix[2] = bXYZ[0] * S[2];
    outMatrix[3] = rXYZ[1] * S[0]; outMatrix[4] = gXYZ[1] * S[1]; outMatrix[5] = bXYZ[1] * S[2];
    outMatrix[6] = rXYZ[2] * S[0]; outMatrix[7] = gXYZ[2] * S[1]; outMatrix[8] = bXYZ[2] * S[2];
    return true;
}

// ============================================================================
// SECTION: Color Space Constants
// ============================================================================

// sRGB / BT.709 primaries (D65)
static const DisplayPrimariesData g_srgbPrimaries = {
    0.6400f, 0.3300f, 0.3000f, 0.6000f, 0.1500f, 0.0600f, 0.3127f, 0.3290f
};

// BT.2020 primaries (D65)
static const DisplayPrimariesData g_bt2020Primaries = {
    0.7080f, 0.2920f, 0.1700f, 0.7970f, 0.1310f, 0.0460f, 0.3127f, 0.3290f
};

// D50 illuminant (ICC PCS white point)
static const float g_d50XYZ[3] = { 0.9642f, 1.0000f, 0.8249f };

// D65 illuminant
static const float g_d65XYZ[3] = { 0.9505f, 1.0000f, 1.0890f };

// Bradford matrix for D65 -> D50 chromatic adaptation (ICC spec / Bruce Lindbloom)
static const float g_bradfordD65toD50[9] = {
     1.0478112f,  0.0228866f, -0.0501270f,
     0.0295424f,  0.9904844f, -0.0170491f,
    -0.0092345f,  0.0150436f,  0.7521316f
};

// ============================================================================
// SECTION: MHC2 Matrix Computation
// ============================================================================

bool ComputeMhcForwardRGB(const DisplayPrimariesData& srcPrimaries,
                          const DisplayPrimariesData& displayPrimaries,
                          const float* whiteBalanceGains, float outResult9[9]) {
    float srcToXYZ[9], displayToXYZ[9], displayFromXYZ[9];
    if (!BuildRGBtoXYZ(srcPrimaries, srcToXYZ) || !BuildRGBtoXYZ(displayPrimaries, displayToXYZ)
        || !MatInv3(displayToXYZ, displayFromXYZ)) {
        return false;
    }
    // Apply white balance gains to srcToXYZ columns (von Kries in wire RGB space)
    if (whiteBalanceGains) {
        // Column 0 (R): rows 0,3,6 of row-major matrix
        srcToXYZ[0] *= whiteBalanceGains[0]; srcToXYZ[3] *= whiteBalanceGains[0]; srcToXYZ[6] *= whiteBalanceGains[0];
        // Column 1 (G): rows 1,4,7
        srcToXYZ[1] *= whiteBalanceGains[1]; srcToXYZ[4] *= whiteBalanceGains[1]; srcToXYZ[7] *= whiteBalanceGains[1];
        // Column 2 (B): rows 2,5,8
        srcToXYZ[2] *= whiteBalanceGains[2]; srcToXYZ[5] *= whiteBalanceGains[2]; srcToXYZ[8] *= whiteBalanceGains[2];
    }
    // MHC2 = inv(displayRGBtoXYZ) * srcRGBtoXYZ_scaled  (RGB->RGB: source/wire -> display-native)
    MatMul3(displayFromXYZ, srcToXYZ, outResult9);
    return true;
}

DisplayPrimariesData MhcSourcePrimaries(const MHC2ProfileParams& params) {
    if (!params.isHDR) return g_srgbPrimaries;
    if (params.primariesEnabled) {
        DisplayPrimariesData src = params.displayPrimaries;  // native R/G/B + measured native white
        src.Wx = 0.3127f;                                    // ...but src TARGETS D65 (white move =
        src.Wy = 0.3290f;                                    //    the src <-> display white delta)
        return src;
    }
    return g_bt2020Primaries;  // no measured primaries -> display == src -> identity (old no-op)
}

bool MhcWhiteBalanceGains(const DisplayPrimariesData& src, float wx, float wy, float outGains[3]) {
    outGains[0] = outGains[1] = outGains[2] = 1.0f;
    if (!std::isfinite(wx) || !std::isfinite(wy) || !(wy > 1e-6f) || !(wx > 0.0f) || wx + wy >= 1.0f) return false;
    float toXYZ[9], fromXYZ[9];
    if (!BuildRGBtoXYZ(src, toXYZ) || !MatInv3(toXYZ, fromXYZ)) return false;
    const float T[3] = { wx / wy, 1.0f, (1.0f - wx - wy) / wy };   // target white, Y = 1
    float g[3];
    for (int r = 0; r < 3; r++) {
        g[r] = fromXYZ[r * 3 + 0] * T[0] + fromXYZ[r * 3 + 1] * T[1] + fromXYZ[r * 3 + 2] * T[2];
        if (!std::isfinite(g[r]) || !(g[r] > 0.0f)) return false;
    }
    outGains[0] = g[0]; outGains[1] = g[1]; outGains[2] = g[2];
    return true;
}

float MhcSdrWhiteScale(const MHC2ProfileParams& params) {
    if (params.isHDR) return 1.0f;
    const bool hasWB = (params.whiteBalanceGains[0] != 1.0f || params.whiteBalanceGains[1] != 1.0f
                        || params.whiteBalanceGains[2] != 1.0f);
    if (!hasWB) return 1.0f;
    const DisplayPrimariesData& displayPrim = params.primariesEnabled ? params.displayPrimaries : g_srgbPrimaries;
    float base[9], full[9];
    if (!ComputeMhcForwardRGB(g_srgbPrimaries, displayPrim, nullptr, base) ||
        !ComputeMhcForwardRGB(g_srgbPrimaries, displayPrim, params.whiteBalanceGains, full))
        return 1.0f;
    auto maxRowSum = [](const float m[9]) {
        return (std::max)({ m[0] + m[1] + m[2], m[3] + m[4] + m[5], m[6] + m[7] + m[8] });
    };
    const float baseMax = (std::max)(maxRowSum(base), 1.0f);
    const float fullMax = maxRowSum(full);
    return fullMax > baseMax ? baseMax / fullMax : 1.0f;
}

namespace {
thread_local int t_mhcQuiet = 0;   // MhcQuietLog depth on this thread
bool Loud() { return t_mhcQuiet == 0; }
}  // namespace

MhcQuietLog::MhcQuietLog() { ++t_mhcQuiet; }
MhcQuietLog::~MhcQuietLog() { --t_mhcQuiet; }

void ComputeMHC2Matrix(const DisplayPrimariesData& srcPrimaries,
                       const DisplayPrimariesData& displayPrimaries,
                       bool isHDR, float outMHC[12],
                       const float* whiteBalanceGains,
                       float* outAsAppliedRGB,
                       float* outWhiteScale) {
    // The MHC2 driver pipeline:
    //   wire → DeGamma → RGBtoXYZ → [MHC2 matrix] → XYZtoRGB → ReGamma → LUT → display
    //
    // The driver wraps with implicit sRGB (SDR) or BT.2020 (HDR) RGB↔XYZ conversions.
    // The full chain from content to display output:
    //   displayed_XYZ = displayRGBtoXYZ * XYZtoWire * MHC2 * WireToXYZ * input_linear
    //
    // For correct colors: displayed_XYZ = srcRGBtoXYZ * input_linear
    // Therefore: displayRGBtoXYZ * MHC2 = srcRGBtoXYZ
    //   MHC2 = inv(displayRGBtoXYZ) * srcRGBtoXYZ
    // (For SDR and the legacy BT.2020-src HDR path the wire == src so the wire factors cancel; for
    // the native-src HDR path wire (BT.2020) != src (native) — but since Windows applies the matrix
    // directly to linear RGB with no XYZ wrap, "src" just SELECTS how that linear RGB is interpreted.
    // Native src ⇒ the matrix is a diagonal white-only move; the 3D LUT owns the BT.2020→native gamut.
    // See GenerateMHC2Profile's source-primaries note.)
    //
    // As-applied basis (SDR corrected 2026-06-26, SDR_MHC2_XYZ_BASIS_BUG.md; HDR corrected 2026-09-23):
    // Windows consumes the MHC2 matrix as a CIEXYZ "3x4 XYZ→XYZ adjustment", composing
    // SrcRGBtoXYZ * Adjust * XYZtoTgtRGB. In the source/target RGB basis the as-applied transform is
    // therefore inv(B) * M * B (B = that basis's RGB→XYZ NPM, M = the emitted tag matrix) — NOT a
    // direct, wrap-free RGB→RGB apply — in BOTH modes:
    //   * SDR: B = sRGB @ D65.
    //   * HDR: B = BT.2020 @ D65 (the Advanced-Color scanout container).
    // We COMPUTE `result` as the intended RGB→RGB forward transform inv(displayRGBtoXYZ) * srcRGBtoXYZ
    // (= display_XYZtoRGB ∘ source_RGBtoXYZ, matching dantmnf/MHC2Gen), then emit it CONJUGATED into
    // the mode's basis — emit B*result*inv(B) — so the as-applied inv(B)*emit*B == result exactly.
    //
    // HW evidence:
    //   * SDR (PA32UCXR, 2026-06-26): the unconjugated wrap over-desaturated every primary ~3 dE;
    //     conjugated, R/G land on sRGB and white on D65 to meter noise.
    //   * HDR (PA32UCXR, 2026-09-23): HDR used to be emitted DIRECTLY on the claim that its
    //     near-diagonal white-only matrix was "~invariant under the BT.2020 wrap (~0.016 white error)"
    //     — a claim judged on WHITE ONLY. For native white 0.3257/0.3275 → D65 on native primaries
    //     R 0.6926/0.3030 G 0.1809/0.7510 B 0.1521/0.0649, `result` = diag(0.915, 1.034, 1.029) but the
    //     direct emission's as-applied inv(B2020)*M*B2020 = [[0.904 −0.029 −0.033][0.050 1.046 0.013]
    //     [−0.001 0 1.028]]: ~5 % of red drive leaked into green. Measured red shifted from native
    //     0.690/0.303 to 0.668–0.682/0.310–0.315 at mid levels, and above the panel peak (red channel
    //     saturated, leaked green still growing with the linear signal) full-signal red turned ORANGE
    //     (x 0.60 y 0.39, 804 nits vs native pure red 485 nits). The wrap model predicted the pre-refine
    //     white 0.3015/0.3386, which matched the measured refine round-1 greys 0.298/0.340 exactly (an
    //     sRGB-basis wrap would predict 0.279/0.345 — the basis is BT.2020). Conjugated, the as-applied
    //     transform IS the diagonal: pure red stays pure red, white lands on D65 pre-refine.
    // The earlier "no XYZ wrap" conclusion from the HDR white-correction work distinguished matrix
    // ORDER, not wrap PRESENCE. That order finding still stands: prior code used the REVERSED order
    // srcRGBtoXYZ * inv(displayRGBtoXYZ) on a false "operates in XYZ space" assumption; verified
    // 2026-06-21 to leave the panel's native white uncorrected — HDR white stayed ~native 0.323 vs D65
    // 0.313 because the warm-channel reduction came out as an (impossible, no-headroom) cool-channel
    // boost at peak. SDR masked it via the post-install refine loop; HDR has none.
    //
    // No Bradford adaptation - the matrix maps source↔native RGB linearly. The native→D65 white
    // move is encoded in displayRGBtoXYZ, which MUST be built with the panel's MEASURED native
    // white (so set_white carries the native display white, NOT the D65 target).
    //
    // White balance gains (optional): diagonal RGB scaling in wire space.
    // Baked into the matrix by scaling each column of srcToXYZ before the multiply:
    //   srcToXYZ_scaled[col_i] = srcToXYZ[col_i] * gains[i]
    // This shifts the white point from D65 to the target in a single matrix pass.

    float result[9];
    if (!ComputeMhcForwardRGB(srcPrimaries, displayPrimaries, whiteBalanceGains, result)) {
        if (Loud()) std::cerr << "MHC2 matrix: degenerate primaries, using identity" << std::endl;
        memset(outMHC, 0, sizeof(float) * 12);
        outMHC[0] = outMHC[5] = outMHC[10] = 1.0f;  // 3x4 identity (row-major)
        if (outAsAppliedRGB) { memset(outAsAppliedRGB, 0, sizeof(float) * 9); outAsAppliedRGB[0] = outAsAppliedRGB[4] = outAsAppliedRGB[8] = 1.0f; }
        if (outWhiteScale) *outWhiteScale = 1.0f;
        return;
    }

    // SDR: keep a white-balance target reachable at full drive (audit T1.6 / D5). A white move sends
    // reference white (1,1,1) to display RGB r = result·1 whose luminance-weighted mean is 1, so
    // max(r) >= 1 whenever white moves; the MHC2 1D LUT is indexed on [0,1], so channels above 1
    // clip (from code ~237/255 for a D50 target) and full-drive white misses the target.
    // Only the part the WHITE-BALANCE gains add is removed here: the transform is scaled by
    // max(base·1) / max(result·1), base = the same transform without the gains. With an sRGB / D65
    // display (base white = (1,1,1)) that is full normalisation (max drive exactly 1, white exactly on
    // the target). A measured native white (the display primaries' own white move) is left as it was:
    // DLC owns that excess — its closed-loop grayscale refine lands the achievable target-white peak
    // from MEASURED channel peaks (non-additivity included) and its matrix twin
    // (DLC/src/dlc/mhc_cube.py mhc2_matrix) models this transform unscaled. Cost 1 - scale is shown
    // in the MHC label. HDR is left alone: linear signal relative to 10000 nits has headroom.
    float whiteScale = 1.0f;
    if (!isHDR && whiteBalanceGains) {
        auto maxRowSum = [](const float m[9]) {
            return (std::max)({ m[0] + m[1] + m[2], m[3] + m[4] + m[5], m[6] + m[7] + m[8] });
        };
        float base[9];
        if (ComputeMhcForwardRGB(srcPrimaries, displayPrimaries, nullptr, base)) {
            const float baseMax = (std::max)(maxRowSum(base), 1.0f);
            const float fullMax = maxRowSum(result);
            if (fullMax > baseMax) {
                whiteScale = baseMax / fullMax;
                for (float& v : result) v *= whiteScale;
                if (Loud()) std::cout << "MHC2: SDR white-balance move kept reachable: x" << whiteScale << " ("
                          << (1.0f - whiteScale) * 100.0f << " % peak)" << std::endl;
            }
        }
    }
    if (outWhiteScale) *outWhiteScale = whiteScale;

    if (Loud()) {
        std::cout << "MHC2 matrix (RGB-to-RGB, source->display):" << std::endl;
        std::cout << "  [" << result[0] << ", " << result[1] << ", " << result[2] << "]" << std::endl;
        std::cout << "  [" << result[3] << ", " << result[4] << ", " << result[5] << "]" << std::endl;
        std::cout << "  [" << result[6] << ", " << result[7] << ", " << result[8] << "]" << std::endl;
    }

    // Capture the NET as-applied RGB->RGB transform (WB baked in) BEFORE the basis conjugation
    // below overwrites `result` with the emitted tag. This pre-conjugation `result` is what the
    // panel sees in BOTH modes (Windows applies inv(B)*emit*B == result), and what the live
    // grayscale full-preview shader reproduces (SDR). (mhc_icc.cpp:306 pipeline.)
    if (outAsAppliedRGB) memcpy(outAsAppliedRGB, result, sizeof(float) * 9);

    // Basis conjugation (SDR_MHC2_XYZ_BASIS_BUG.md; HDR 2026-09-23 — see the basis note above).
    // Windows consumes the MHC2 matrix as a CIEXYZ "3x4 XYZ→XYZ adjustment", composing
    // SrcRGBtoXYZ * Adjust * XYZtoTgtRGB; for src = tgt = B (sRGB for SDR, BT.2020 for HDR) the
    // as-applied transform is inv(B)*emit*B. `result` is a direct RGB→RGB matrix, so emit it
    // conjugated into that basis (store B*result*inv(B)) and the as-applied result is exactly
    // `result`. B*result*inv(B) is the spec-correct XYZ→XYZ adjustment, and because it conjugates
    // `result` it carries the white-balance gains already baked into srcToXYZ above (a simplified
    // B*inv(native) form would drop them). The SDR arithmetic is unchanged from the 2026-06-26 fix.
    {
        const DisplayPrimariesData& basisPrim = isHDR ? g_bt2020Primaries : g_srgbPrimaries;
        float basisToXYZ[9], basisFromXYZ[9], tmp[9], emit[9];
        if (BuildRGBtoXYZ(basisPrim, basisToXYZ) && MatInv3(basisToXYZ, basisFromXYZ)) {
            MatMul3(basisToXYZ, result, tmp);   // B * result
            MatMul3(tmp, basisFromXYZ, emit);   // (B * result) * inv(B)
            memcpy(result, emit, sizeof(float) * 9);
            if (Loud()) {
                std::cout << "MHC2 matrix (" << (isHDR ? "HDR BT.2020" : "SDR sRGB")
                          << " XYZ-basis emit, B*M*inv(B)):" << std::endl;
                std::cout << "  [" << result[0] << ", " << result[1] << ", " << result[2] << "]" << std::endl;
                std::cout << "  [" << result[3] << ", " << result[4] << ", " << result[5] << "]" << std::endl;
                std::cout << "  [" << result[6] << ", " << result[7] << ", " << result[8] << "]" << std::endl;
            }
        }
    }

    // Pack into 3x4 row-major (4th column = 0)
    outMHC[0]  = result[0]; outMHC[1]  = result[1]; outMHC[2]  = result[2]; outMHC[3]  = 0.0f;
    outMHC[4]  = result[3]; outMHC[5]  = result[4]; outMHC[6]  = result[5]; outMHC[7]  = 0.0f;
    outMHC[8]  = result[6]; outMHC[9]  = result[7]; outMHC[10] = result[8]; outMHC[11] = 0.0f;
}

// ============================================================================
// SECTION: Scanout (the profile's matrix + LUTs, shared by the bake and the live preview)
// ============================================================================

float QuantizeS15Fixed16(float f) {
    return (float)FloatToS15Fixed16(f) / 65536.0f;
}

bool ComputeMhcScanoutBase(const MHC2ProfileParams& params, MhcScanout& out) {
    out = MhcScanout{};
    out.isHDR = params.isHDR;
    // SDR: 1024 entries (sRGB signal, sufficient for 8-bit output)
    // HDR: 4096 entries (PQ signal needs more precision at low luminance due to steep slope)
    out.lutSize = params.isHDR ? 4096 : 1024;
    ComputeMhcScanoutMatrix(params, out);
    return ComputeMhcScanoutBaseLuts(params, out);
}

void ComputeMhcScanoutMatrix(const MHC2ProfileParams& params, MhcScanout& out) {
    // Matrix (source primaries: see GenerateMHC2Profile).
    const DisplayPrimariesData srcPrim = MhcSourcePrimaries(params);
    const DisplayPrimariesData& displayPrim = params.primariesEnabled ? params.displayPrimaries : srcPrim;
    const bool hasWB = (params.whiteBalanceGains[0] != 1.0f || params.whiteBalanceGains[1] != 1.0f
                        || params.whiteBalanceGains[2] != 1.0f);
    ComputeMHC2Matrix(srcPrim, displayPrim, params.isHDR, out.emit, hasWB ? params.whiteBalanceGains : nullptr);

    // What the WRITTEN tag does: Windows reads the s15Fixed16 matrix and applies it as inv(B) * M * B in the
    // mode's basis (ComputeMHC2Matrix), so the reproduction uses the quantized matrix, conjugated back.
    {
        double q[9], bTo[9], bFrom[9];
        for (int r = 0; r < 3; r++)
            for (int c = 0; c < 3; c++) q[r * 3 + c] = QuantizeS15Fixed16(out.emit[r * 4 + c]);
        const DisplayPrimariesData& basisPrim = params.isHDR ? g_bt2020Primaries : g_srgbPrimaries;
        float bToF[9], bFromF[9];
        if (BuildRGBtoXYZ(basisPrim, bToF) && MatInv3(bToF, bFromF)) {
            for (int i = 0; i < 9; i++) { bTo[i] = bToF[i]; bFrom[i] = bFromF[i]; }
            double t[9];
            for (int r = 0; r < 3; r++)       // t = inv(B) * q
                for (int c = 0; c < 3; c++)
                    t[r * 3 + c] = bFrom[r * 3 + 0] * q[0 * 3 + c] + bFrom[r * 3 + 1] * q[1 * 3 + c]
                                 + bFrom[r * 3 + 2] * q[2 * 3 + c];
            for (int r = 0; r < 3; r++)       // applied = t * B
                for (int c = 0; c < 3; c++)
                    out.applied[r * 3 + c] = (float)(t[r * 3 + 0] * bTo[0 * 3 + c] + t[r * 3 + 1] * bTo[1 * 3 + c]
                                                   + t[r * 3 + 2] * bTo[2 * 3 + c]);
        } else {
            for (int i = 0; i < 9; i++) out.applied[i] = (float)q[i];   // ComputeMHC2Matrix emitted unconjugated
        }
    }
}

bool ComputeMhcScanoutBaseLuts(const MHC2ProfileParams& params, MhcScanout& out) {
    out.isHDR = params.isHDR;
    out.lutSize = params.isHDR ? 4096 : 1024;
    const int lutSize = out.lutSize;
    for (auto& l : out.lut) l.assign(lutSize, 0.0f);
    float* lutR = out.lut[0].data();
    float* lutG = out.lut[1].data();
    float* lutB = out.lut[2].data();

    // SDR GAMMA 2.4: every base source is read at t^(2.4/2.2) instead of t (MHC2ProfileParams::sdrGamma24). The
    // correction composed on top (ComposeMhcScanout) then sees the warped signal too: base + fine-tune together are
    // the calibration, and the warp goes in ahead of all of it.
    const bool warp24 = !params.isHDR && params.sdrGamma24;

    // Resample a correction curve to target size via linear interpolation
    auto resampleCurve = [warp24](const std::vector<float>& src, float* dst, int dstSize) {
        for (int j = 0; j < dstSize; j++) {
            float t = (float)j / (float)(dstSize - 1);
            if (warp24) t = MhcGamma24Warp(t);
            float srcIdx = t * (float)(src.size() - 1);
            int i0 = (int)srcIdx;
            int i1 = (std::min)(i0 + 1, (int)src.size() - 1);
            float frac = srcIdx - floorf(srcIdx);
            dst[j] = std::clamp(src[i0] + (src[i1] - src[i0]) * frac, 0.0f, 1.0f);
        }
    };

    if (params.hasPrecomputedCorrection && !params.corrR.empty() && !params.corrG.empty() && !params.corrB.empty()) {
        // Pre-computed correction curves from 1D .cube: use directly, just resample
        if (Loud()) std::cout << "MHC2: Using pre-computed 1D LUT correction (" << params.corrR.size() << " entries)" << std::endl;
        resampleCurve(params.corrR, lutR, lutSize);
        resampleCurve(params.corrG, lutG, lutSize);
        resampleCurve(params.corrB, lutB, lutSize);
    } else if (params.hasPerChannelTRC && !params.trcR.empty() && !params.trcG.empty() && !params.trcB.empty()) {
        // Per-channel TRC from ICC file: generate independent R/G/B correction LUTs
        // Note: TRC may not reach 1.0 on all channels (e.g. Curves+Matrix HDR profiles where
        // per-channel peaks differ). This is valid data — InvertTRC handles it by clamping.
        // LUT-based profiles with garbage fallback TRC are rejected at import time in gui_mhc.cpp.
        if (params.isHDR) {
            // ICC TRC from HDR-mode profiling (e.g. DisplayCal with PQ pattern generator like
            // Dogegen/Resolve): TRC maps PQ signal → measured linear light (normalized to peak).
            // Use per-channel PQ correction to fix the display's PQ tracking errors.
            if (Loud()) std::cout << "MHC2: Using per-channel TRC for HDR PQ correction (" << params.trcR.size() << " points, peak " << params.peakNits << " nits)" << std::endl;
            GenerateMHC2LUT_FromTRC_HDR(params.trcR, lutR, lutSize, params.peakNits);
            GenerateMHC2LUT_FromTRC_HDR(params.trcG, lutG, lutSize, params.peakNits);
            GenerateMHC2LUT_FromTRC_HDR(params.trcB, lutB, lutSize, params.peakNits);
        } else {
            // The inverted TRC aimed at t^2.4 is the 2.2 aim read at the warp: (t^(2.4/2.2))^2.2.
            float targetGamma = warp24 ? 2.4f : 2.2f;
            if (Loud()) std::cout << "MHC2: Using per-channel TRC (" << params.trcR.size() << " points, target gamma " << targetGamma << ")" << std::endl;
            GenerateMHC2LUT_FromTRC_SDR(params.trcR, lutR, lutSize, targetGamma);
            GenerateMHC2LUT_FromTRC_SDR(params.trcG, lutG, lutSize, targetGamma);
            GenerateMHC2LUT_FromTRC_SDR(params.trcB, lutB, lutSize, targetGamma);
        }
    } else if (params.isHDR) {
        GenerateMHC2LUT_HDR_Channel(params.grayscale, params.peakNits, lutR, lutSize, 0);
        GenerateMHC2LUT_HDR_Channel(params.grayscale, params.peakNits, lutG, lutSize, 1);
        GenerateMHC2LUT_HDR_Channel(params.grayscale, params.peakNits, lutB, lutSize, 2);
    } else {
        // The base curve (or identity) read at the warp; its own use24Gamma is the TRC tag's (see sdrGamma24).
        GrayscaleData gs = params.grayscale;
        gs.use24Gamma = warp24;
        GenerateMHC2LUT_SDR_Channel(gs, lutR, lutSize, 0);
        GenerateMHC2LUT_SDR_Channel(gs, lutG, lutSize, 1);
        GenerateMHC2LUT_SDR_Channel(gs, lutB, lutSize, 2);
    }
    return true;
}

// ---- the refresh-rate trim (types.h MhcRefreshTrim) ---------------------------------------------------------------

double MhcRefreshTrimGain(const MhcRefreshTrim& t, double nits) {
    const size_t n = (std::min)(t.nits.size(), t.lnGain.size());
    if (!t.active || n == 0 || !std::isfinite(nits)) return 1.0;
    const double top = t.nits[n - 1], v1 = t.lnGain[n - 1];
    const bool fade = t.peakNits > top;                                 // a peak above the measurements: fade out there
    double y = nits;
    if (t.peakNits > 0.0 && !fade && y > t.peakNits) y = t.peakNits;   // a peak at or below the top level: held there
    const double ly = std::log10((std::max)(y, 1e-6)), l1 = std::log10(top);
    if (ly <= std::log10(t.nits[0])) return std::exp(t.lnGain[0]);    // held below the lowest level
    for (size_t i = 1; i < n; i++) {
        const double l0 = std::log10(t.nits[i - 1]), lb = std::log10(t.nits[i]);
        if (ly <= lb) {
            const double w = lb > l0 ? (ly - l0) / (lb - l0) : 1.0;
            return std::exp(t.lnGain[i - 1] + (t.lnGain[i] - t.lnGain[i - 1]) * w);
        }
    }
    // Above the top level, nothing was measured: the trim fades out to g = 1, moving only toward it. The top segment's
    // slope in log level carries on only where it heads toward g = 1 (one level has none).
    if (v1 == 0.0) return 1.0;
    double s = 0.0;
    if (n > 1) {
        const double l0 = std::log10(t.nits[n - 2]);
        s = l1 > l0 ? (v1 - t.lnGain[n - 2]) / (l1 - l0) : 0.0;
        if (s * v1 > 0.0) s = 0.0;                                      // heading away from g = 1: not followed
    }
    if (!fade) {
        // No peak above the measurements: that slope until it reaches g = 1 (held without one).
        const double v = v1 + s * (ly - l1);
        return std::exp(v1 > 0.0 ? (std::max)(v, 0.0) : (std::min)(v, 0.0));
    }
    // From the top level (its gain, that slope) to g = 1, flat, at the panel's peak: a cubic Hermite in log level whose
    // start slope is at most 3x the mean (Fritsch-Carlson), so it is monotone and never passes g = 1. A dimming trim
    // fading out only adds light; a brightening one takes it away, so its fade is stretched past the peak where needed
    // to keep the trimmed light rising at least half as fast as the level (|d ln g / d ln y| <= 3 v1 / (h ln 10)).
    // Stretch the fade past peak for BOTH brightening and dimming trims (|v1|) so |d ln g / d ln y| <= 0.5 < 1,
    // keeping y / g(y) strictly monotone and the fixed-point map y = nits * g(y) contracting.
    double lp = std::log10(t.peakNits);
    if (v1 != 0.0) lp = (std::max)(lp, l1 + 6.0 * std::fabs(v1) / std::log(10.0));
    const double h = lp - l1, u = (std::min)((ly - l1) / h, 1.0);
    const double d = -v1 / h;                                           // the mean slope to g = 1
    const double m0 = s / d > 3.0 ? 3.0 * d : s;                        // s has d's sign, or is 0
    const double h00 = (2.0 * u - 3.0) * u * u + 1.0, h10 = ((u - 2.0) * u + 1.0) * u;
    return std::exp(v1 * h00 + h * m0 * h10);
}

double MhcRefreshTrimTarget(const MhcRefreshTrim& t, double nits) {
    if (!t.active || !(nits > 0.0) || !std::isfinite(nits)) return nits;
    // The knots are keyed by the 60-Hz light of the DRIVE: the drive whose 60-Hz light is y shows y / g(y) at the rate,
    // so solve y = nits * g(y). A contraction while |d ln g / d ln y| < 1 (~0.01 on the measured levels, ~0.05 on the
    // fade above them): iterated until it stops moving, with a bracketed bisection fallback if it didn't converge.
    double y = nits * MhcRefreshTrimGain(t, nits);
    bool converged = false;
    for (int k = 0; k < 64; k++) {
        const double next = nits * MhcRefreshTrimGain(t, y);
        const bool done = std::fabs(next - y) <= 1e-14 * y;
        y = next;
        if (done) { converged = true; break; }
    }
    if (!converged) {
        double lo = nits * 0.25, hi = nits * 4.0;
        while (lo / MhcRefreshTrimGain(t, lo) > nits && lo > 1e-12) lo *= 0.5;
        while (hi / MhcRefreshTrimGain(t, hi) < nits && hi < 1e9) hi *= 2.0;
        for (int k = 0; k < 80; k++) {
            const double mid = 0.5 * (lo + hi);
            if (mid / MhcRefreshTrimGain(t, mid) < nits) lo = mid;
            else hi = mid;
        }
        y = 0.5 * (lo + hi);
    }
    return y;
}

namespace {

double MhcPqEotfD(double pq) {
    const double e = std::pow(std::clamp(pq, 0.0, 1.0), 1.0 / 78.84375);
    const double num = (std::max)(e - 0.8359375, 0.0);
    return std::pow(num / (18.8515625 - 18.6875 * e), 1.0 / 0.1593017578125);   // relative to 10000 nits
}

double MhcPqOetfLocal(double l) {
    const double ym = std::pow((std::max)(l, 0.0), 0.1593017578125);
    return std::pow((0.8359375 + 18.8515625 * ym) / (1.0 + 18.6875 * ym), 78.84375);
}

// Linear interpolation of a LUT between its entries (the hardware's), at signal v in [0,1].
double TrimLutAt(const std::vector<float>& lut, double v) {
    const int n = (int)lut.size();
    const double idx = std::clamp(v, 0.0, 1.0) * (double)(n - 1);
    const int i0 = (std::min)((int)std::floor(idx), n - 1);
    const int i1 = (std::min)(i0 + 1, n - 1);
    const double t = idx - (double)i0;
    return (double)lut[i0] + ((double)lut[i1] - (double)lut[i0]) * t;
}

// The signal whose calibrated drive is `d`: the inverse of a non-decreasing LUT (its running maximum), linear between
// entries; a flat stretch answers its lowest signal.
double TrimInvert(const std::vector<float>& env, double d) {
    const int n = (int)env.size();
    if (d <= (double)env[0]) return 0.0;
    if (d >= (double)env[n - 1]) {
        int j = n - 1;
        while (j > 0 && env[j - 1] >= env[n - 1]) j--;
        return (double)j / (double)(n - 1);
    }
    int lo = 0, hi = n - 1;   // env[lo] < d <= env[hi]
    while (hi - lo > 1) {
        const int mid = (lo + hi) / 2;
        if ((double)env[mid] < d) lo = mid; else hi = mid;
    }
    const double t = (d - (double)env[lo]) / ((double)env[hi] - (double)env[lo]);
    return ((double)lo + t) / (double)(n - 1);
}

// One channel's trim stage. `cal` = the calibration's drives (base + correction, before desktop gamma), `fin` = the
// drives the stages before produce (desktop gamma included), both unclamped; fin becomes the trimmed, quantized LUT.
// `neutral` = what the as-applied matrix makes of a neutral grey in this channel (its row sum: grey light L arrives
// here as neutral * L). The DIP's response is a function of the GREY's light, so the gain is read at light / neutral
// (2026-11-14: read at the channel's own light, the three channels of one grey took gains from levels up to 0.05
// decade apart: ~1e-4 of chromaticity and ~0.03 % of luminance at the top levels on the PA32's 0.92 / 1.03 / 1.03).
void ApplyRefreshTrim(const MhcRefreshTrim& trim, const std::vector<float>& cal, float* fin, int n, double neutral) {
    std::vector<float> c((size_t)n), env((size_t)n);
    for (int j = 0; j < n; j++) {
        c[j] = std::clamp(cal[j], 0.0f, 1.0f);                         // what the panel is driven with
        env[j] = j ? (std::max)(env[j - 1], c[j]) : c[j];
    }
    for (int j = 0; j < n; j++) {
        // The signal whose calibrated 60-Hz light this drive gives: the entry's own input where no stage after the
        // calibration moved it (no desktop gamma, or above its SDR white), else read off the calibration.
        const double code = fin[j] == cal[j] ? (double)j / (double)(n - 1)
                                             : TrimInvert(env, std::clamp((double)fin[j], 0.0, 1.0));
        const double light = MhcPqEotfD(code) * 10000.0;                // its 60-Hz light (nits)
        const double grey = light / neutral;                             // the light of the grey it belongs to
        const double wantGrey = MhcRefreshTrimTarget(trim, grey);        // that grey's 60-Hz light to drive instead
        // (g = 1 there: the entry's own signal, so a trim of gain 1 reproduces the untrimmed LUT exactly.)
        const double drive =
            TrimLutAt(c, wantGrey == grey ? code : MhcPqOetfLocal(wantGrey * neutral / 10000.0));
        fin[j] = QuantizeS15Fixed16(std::clamp((float)drive, 0.0f, 1.0f));
    }
}

}  // namespace

void ComposeMhcScanout(const MHC2ProfileParams& params, const MhcScanout& base, MhcScanout& out) {
    if (&out != &base) out = base;
    // Order: correction grayscale first (calibration), then desktop gamma (look), then the refresh trim (the panel's
    // response at this rate). DG after the correction so correction GS sees un-DG'd values matching calibration.
    const bool hasDG = params.isHDR && params.desktopGammaEnabled;
    const bool hasCorrGS = params.correctionGrayscaleEnabled && params.correctionGrayscale.enabled;
    const bool hasTrim = params.isHDR && params.refreshTrim.active && !params.refreshTrim.nits.empty() &&
                         params.refreshTrim.nits.size() == params.refreshTrim.lnGain.size();
    // DG reference white = the display's SDR white level; a non-finite / non-positive value keeps the
    // original 80-nit reference rather than baking garbage.
    const float dgWhiteNits = (std::isfinite(params.sdrWhiteNits) && params.sdrWhiteNits > 0.0f)
        ? params.sdrWhiteNits : 80.0f;
    const float pqPeak = params.isHDR ? PqOETF(params.peakNits / 10000.0f) : 0.0f;

    std::vector<float> cal;   // the trim's model of the panel: the calibration's drives (base + correction)
    for (int ch = 0; ch < 3; ch++) {
        float* lut = out.lut[ch].data();
        const int n = (int)out.lut[ch].size();
        if (hasTrim) cal.assign((size_t)n, 0.0f);
        for (int j = 0; j < n; j++) {
            float v = lut[j];  // Base LUT output (signal domain)

            if (params.isHDR) {
                // HDR: LUT output is PQ signal

                // Correction grayscale first (calibration refinement)
                // Must precede DG so the correction curve sees un-DG'd values
                // matching its calibration conditions.
                if (hasCorrGS) {
                    v = EvalGrayscaleHDR_Channel(v, params.correctionGrayscale, pqPeak, ch);
                }
                if (hasTrim) cal[j] = v;

                // Desktop gamma: sRGB→2.2 over the SDR range (0, SDR white], per channel
                if (hasDG) {
                    v = DesktopGammaPQ(v, dgWhiteNits);
                }
            } else {
                // SDR: LUT output is sRGB signal

                // Correction grayscale (fine-tuning on top of base). SIGNAL-domain
                // (mirrors GenerateMHC2LUT_SDR_Channel): feed the signal `v` straight into
                // the eval — NO sRGB decode/encode around it, or the slot index would land on
                // the wrong slider. GAMMA 2.4 is not composed here: it is in the base already,
                // ahead of both curves (ComputeMhcScanoutBaseLuts, sdrGamma24).
                if (hasCorrGS) {
                    v = EvalGrayscaleSDR_Channel(v, params.correctionGrayscale, ch);
                }
            }

            // The file stores s15Fixed16: quantized here, so the preview reads what Windows reads.
            if (hasTrim) lut[j] = v;   // quantized by the trim stage below
            else lut[j] = QuantizeS15Fixed16(std::clamp(v, 0.0f, 1.0f));
        }
        // The refresh trim last (HDR): whatever the stages above make the panel show at 60 Hz, at the trim's rate.
        if (hasTrim) {
            const double neutral = (double)out.applied[ch * 3 + 0] + (double)out.applied[ch * 3 + 1] +
                                   (double)out.applied[ch * 3 + 2];
            ApplyRefreshTrim(params.refreshTrim, cal, lut, n, std::isfinite(neutral) && neutral > 0.0 ? neutral : 1.0);
        }
    }
}

bool ComputeMhcScanout(const MHC2ProfileParams& params, MhcScanout& out) {
    if (!ComputeMhcScanoutBase(params, out)) return false;
    ComposeMhcScanout(params, out, out);
    return true;
}

// The reference evaluation is in double: the exact curves (PQ without PqOETF's 1e-10 floor, so linear black is the
// standard's PQ(0) = c1^m2), the exact interpolation between the file's entries. The shader is measured against it.
static double MhcPqOetfD(double l) {
    const double ym = std::pow((std::max)(l, 0.0), 0.1593017578125);
    return std::pow((0.8359375 + 18.8515625 * ym) / (1.0 + 18.6875 * ym), 78.84375);
}
static double MhcSrgbOetfD(double l) { return l <= 0.0031308 ? l * 12.92 : 1.055 * std::pow(l, 1.0 / 2.4) - 0.055; }

static double MhcLutAt(const std::vector<float>& lut, int n, double v) {
    const double idx = std::clamp(v, 0.0, 1.0) * (double)(n - 1);
    const double i0f = std::floor(idx);
    const int i0 = (int)i0f;
    const int i1 = (std::min)(i0 + 1, n - 1);
    const double t = idx - i0f;
    const double a = lut[i0], b = lut[i1];
    return a + (b - a) * t;
}

void EvalMhcScanout(const MhcScanout& s, const float lin[3], float out[3]) {
    double c[3];
    for (int i = 0; i < 3; i++) c[i] = std::clamp((double)lin[i], 0.0, 1.0);
    for (int r = 0; r < 3; r++) {
        double m = (double)s.applied[r * 3 + 0] * c[0] + (double)s.applied[r * 3 + 1] * c[1]
                 + (double)s.applied[r * 3 + 2] * c[2];
        m = std::clamp(m, 0.0, 1.0);
        const double e = s.isHDR ? MhcPqOetfD(m) : MhcSrgbOetfD(m);
        out[r] = (float)MhcLutAt(s.lut[r], s.lutSize, e);
    }
}

// ============================================================================
// SECTION: MD5 Hashing
// ============================================================================

static bool ComputeMD5(const uint8_t* data, size_t size, uint8_t outHash[16]) {
    HCRYPTPROV hProv = 0;
    HCRYPTHASH hHash = 0;

    if (!CryptAcquireContext(&hProv, nullptr, nullptr, PROV_RSA_FULL, CRYPT_VERIFYCONTEXT)) {
        return false;
    }

    if (!CryptCreateHash(hProv, CALG_MD5, 0, 0, &hHash)) {
        CryptReleaseContext(hProv, 0);
        return false;
    }

    if (!CryptHashData(hHash, data, (DWORD)size, 0)) {
        CryptDestroyHash(hHash);
        CryptReleaseContext(hProv, 0);
        return false;
    }

    DWORD hashLen = 16;
    bool ok = CryptGetHashParam(hHash, HP_HASHVAL, outHash, &hashLen, 0) != FALSE;

    CryptDestroyHash(hHash);
    CryptReleaseContext(hProv, 0);
    return ok;
}

// ============================================================================
// SECTION: ICC Profile Generation
// ============================================================================

float DesktopGammaPQ(float pq, float sdrWhiteNits) {
    // In HDR Windows composites SDR content as W * sRGB_EOTF(code), W = the display's SDR white level.
    // Re-encode that with the sRGB OETF relative to W and decode it with a pure 2.2 power: W * code^2.2.
    // Same operations in the same order as the original 80-nit bake, so W = 80 is bit-identical to it.
    float linearNits = PqEOTF(pq) * 10000.0f;
    if (linearNits <= sdrWhiteNits && linearNits > 0.0f) {
        float sdrLinear = linearNits / sdrWhiteNits;
        float srgbEncoded = SrgbOETF(sdrLinear);
        float gamma22 = powf(srgbEncoded, 2.2f);
        return PqOETF(gamma22 * sdrWhiteNits / 10000.0f);
    }
    return pq;
}

bool GenerateMHC2Profile(const MHC2ProfileParams& params, std::vector<uint8_t>& outData) {
    outData.clear();

    // Compute MHC2 3x4 matrix directly from primaries (no Bradford adaptation)
    //
    // SOURCE (target) primaries:
    //   SDR  → sRGB. sRGB is INSIDE the panel's gamut, so it's reachable: blue maps near-identity,
    //          desktop content clamps correctly, no near-zero-red routing.
    //   HDR  → the panel's MEASURED NATIVE primaries (NOT BT.2020). Targeting BT.2020 asks the
    //          MHC2 matrix to map the sub-Rec.2020 panel UP to BT.2020; that routes in-gamut /
    //          desaturated blue (e.g. [0.54,0.54,0.729]) through a near-ZERO native-red drive, and
    //          the panel is sub-additive at near-zero red, so it renders ~0 light there →
    //          RED-CHANNEL COLLAPSE (in-gamut blues rendered WORSE than uncorrected; HW-measured
    //          47-53 dE_ITP vs native ~2-9). With native src, srcRGBtoXYZ shares the panel's
    //          chromaticities with displayRGBtoXYZ, so MHC2 = inv(displayToXYZ)·srcToXYZ degenerates
    //          to a pure DIAGONAL white-only move (native white → D65) with GAMUT IDENTITY — no
    //          remap, no collapse. The panel renders its native gamut at D65 grayscale; the 3D-LUT
    //          layer owns in-gamut color volume (1+1+1 design). Validated 2026-06-23 on PA32UCXR
    //          (via DLC_SRC_NATIVE=1): the four collapsed in-gamut blues dropped 49→13 dE_ITP,
    //          grayscale held D65. See the mhc-blue-red-channel-collapse memo.
    //
    // The native HDR src carries the D65 TARGET white (like the sRGB/BT.2020 src whites); displayPrim
    // carries the panel's MEASURED native white (via set_white, populated when primariesEnabled). The
    // native→D65 move is exactly that src↔display white delta — building src from the native white too
    // would make S_src == S_disp ⇒ ZERO white move (the panel's native white would pass straight
    // through). Wire interpretation: Windows wraps the matrix in the BT.2020 RGB↔XYZ basis (as-applied
    // inv(B)*M*B), and ComputeMHC2Matrix emits the HDR matrix conjugated into that basis so the
    // as-applied transform is EXACTLY the diagonal white-only move on the linear BT.2020-container RGB
    // (per-channel gains, zero crosstalk — HW root cause 2026-09-23: the unconjugated emission leaked
    // ~5 % red into green and turned over-peak red orange). Choosing native src simply REINTERPRETS the
    // incoming BT.2020-container linear RGB as native-gamut+D65 content. The old "wire cancels since
    // wire = src" identity no longer holds for HDR, and that is intentional (the 3D LUT, not the MHC,
    // owns BT.2020→native).
    const DisplayPrimariesData srcPrim = MhcSourcePrimaries(params);
    const DisplayPrimariesData& displayPrim = params.primariesEnabled
        ? params.displayPrimaries : srcPrim;

    if (params.primariesEnabled) {
        std::cout << "MHC2: primariesEnabled=true, isHDR=" << params.isHDR << std::endl;
        std::cout << "MHC2: display primaries: R(" << displayPrim.Rx << "," << displayPrim.Ry
                  << ") G(" << displayPrim.Gx << "," << displayPrim.Gy
                  << ") B(" << displayPrim.Bx << "," << displayPrim.By
                  << ") W(" << displayPrim.Wx << "," << displayPrim.Wy << ")" << std::endl;
    } else {
        std::cout << "MHC2: primariesEnabled=false, identity matrix" << std::endl;
    }

    // Matrix + 1D LUTs: one computation shared with the live edit preview (mhc_preview.h), which reproduces
    // exactly these numbers. Correction grayscale and desktop gamma are composed on top of the base LUT.
    MhcScanout scan;
    if (!ComputeMhcScanout(params, scan)) return false;
    {
        const bool hasDG = params.isHDR && params.desktopGammaEnabled;
        const bool hasCorrGS = params.correctionGrayscaleEnabled && params.correctionGrayscale.enabled;
        const float dgWhiteNits = (std::isfinite(params.sdrWhiteNits) && params.sdrWhiteNits > 0.0f)
            ? params.sdrWhiteNits : 80.0f;
        if (hasDG) std::cout << "MHC2: Desktop gamma (sRGB→2.2, SDR white " << dgWhiteNits
                             << " nits) composed into HDR LUT" << std::endl;
        if (hasCorrGS) std::cout << "MHC2: Correction grayscale composed on top of base LUT" << std::endl;
        if (params.isHDR && params.refreshTrim.active)
            std::cout << "MHC2: Refresh trim " << params.refreshTrim.rateKey << " Hz composed last (gain "
                      << MhcRefreshTrimGain(params.refreshTrim, 0.5) << " at 0.5 nit, "
                      << MhcRefreshTrimGain(params.refreshTrim, 100.0) << " at 100, "
                      << MhcRefreshTrimGain(params.refreshTrim, 1000.0) << " at 1000)" << std::endl;
    }
    const int lutSize = scan.lutSize;

    // Build ICC colorants (D50-adapted)
    // Always use wire-format primaries (sRGB for SDR, BT.2020 for HDR) so the profile's
    // ICC tags match what Windows assumes for the wire format. The MHC2 matrix handles
    // the actual gamut correction independently, just like SDR.
    const DisplayPrimariesData& iccPrimaries = params.isHDR
        ? g_bt2020Primaries
        : g_srgbPrimaries;
    float displayRGBtoXYZ[9];
    if (!BuildRGBtoXYZ(iccPrimaries, displayRGBtoXYZ)) {
        std::cerr << "MHC2: Failed to build display RGB-to-XYZ matrix" << std::endl;
        return false;
    }

    // Apply D65->D50 Bradford adaptation to get D50-adapted colorants
    float adaptedRGBtoXYZ[9];
    MatMul3(g_bradfordD65toD50, displayRGBtoXYZ, adaptedRGBtoXYZ);

    // Profile description
    std::wstring desc = L"DesktopLUT - " + params.monitorName;

    // ========================================================================
    // Build tag data blobs
    // ========================================================================

    // Tag list: desc, cprt, wtpt, rXYZ, gXYZ, bXYZ, rTRC, gTRC, bTRC, chad, lumi, MHC2
    const int numTags = 12;

    // Pre-build all tag data into individual buffers
    std::vector<uint8_t> tagDesc, tagCprt, tagWtpt;
    std::vector<uint8_t> tagRXYZ, tagGXYZ, tagBXYZ;
    std::vector<uint8_t> tagTRC;  // Shared for r/g/bTRC
    std::vector<uint8_t> tagChad, tagLumi, tagMHC2;

    // desc - profile description
    WriteMlucTag(tagDesc, desc);

    // cprt - copyright
    WriteMlucTag(tagCprt, L"DesktopLUT");

    // wtpt - D50-adapted white point (should be D50 for ICC v4)
    WriteXYZTag(tagWtpt, g_d50XYZ[0], g_d50XYZ[1], g_d50XYZ[2]);

    // rXYZ/gXYZ/bXYZ - D50-adapted colorants (columns of adapted matrix)
    WriteXYZTag(tagRXYZ, adaptedRGBtoXYZ[0], adaptedRGBtoXYZ[3], adaptedRGBtoXYZ[6]);
    WriteXYZTag(tagGXYZ, adaptedRGBtoXYZ[1], adaptedRGBtoXYZ[4], adaptedRGBtoXYZ[7]);
    WriteXYZTag(tagBXYZ, adaptedRGBtoXYZ[2], adaptedRGBtoXYZ[5], adaptedRGBtoXYZ[8]);

    // rTRC/gTRC/bTRC - display EOTF tag for CMM-aware apps (shared tag, same offset for all
    // three). SDR: a pure power-law curv (2.2 default, 2.4 for BT.1886) — the owner's "2.2,
    // never piecewise sRGB" rule. HDR: the sRGB piecewise curve — the standards-correct neutral
    // tag matching the MHC2 reference (dantmnf/MHC2Gen). NOTE: in HDR/Advanced-Color Windows
    // ignores this tag for the PQ path; it only affects apps that color-manage against the
    // profile directly. (See WriteParaTagSrgb.)
    if (params.isHDR) {
        WriteParaTagSrgb(tagTRC);
    } else {
        float profileGamma = params.grayscale.use24Gamma ? 2.4f : 2.2f;
        WriteCurvTagGamma(tagTRC, profileGamma);
    }

    // chad - chromatic adaptation matrix (D65 -> D50 Bradford)
    WriteSf32Tag(tagChad, g_bradfordD65toD50);

    // lumi - what Windows reports to apps as the max FULL-FRAME luminance (the peak is the MHC2 tag's); the curves
    // above were scaled to params.peakNits. MhcLumiNits: the peak when the full-frame value is unknown.
    float peakLum = params.isHDR ? MhcLumiNits(params) : 80.0f;
    WriteXYZTag(tagLumi, 0.0f, peakLum, 0.0f);  // Only Y component used for luminance

    // MHC2 - the correction data
    float mhcPeakNits = params.isHDR ? MhcReportedPeakNits(params) : 80.0f;
    WriteMHC2Tag(tagMHC2, scan.emit, scan.lut[0].data(), scan.lut[1].data(), scan.lut[2].data(), lutSize,
                 params.isHDR, mhcPeakNits);

    // ========================================================================
    // Calculate layout
    // ========================================================================

    uint32_t headerSize = 128;
    uint32_t tagTableSize = 4 + numTags * 12;  // tag count + entries

    // Tag data starts after header + tag table
    uint32_t dataStart = headerSize + tagTableSize;
    // Align to 4 bytes
    while (dataStart % 4 != 0) dataStart++;

    // Calculate offsets for each tag
    struct TagEntry {
        uint32_t sig;
        uint32_t offset;
        uint32_t size;
    };
    std::vector<TagEntry> tags;

    uint32_t currentOffset = dataStart;

    auto addTag = [&](uint32_t sig, const std::vector<uint8_t>& data) {
        tags.push_back({ sig, currentOffset, (uint32_t)data.size() });
        currentOffset += (uint32_t)data.size();
        while (currentOffset % 4 != 0) currentOffset++;  // Pad
    };

    auto addSharedTag = [&](uint32_t sig, uint32_t sharedOffset, uint32_t sharedSize) {
        tags.push_back({ sig, sharedOffset, sharedSize });
    };

    addTag(MakeSig("desc"), tagDesc);
    addTag(MakeSig("cprt"), tagCprt);
    addTag(MakeSig("wtpt"), tagWtpt);
    addTag(MakeSig("rXYZ"), tagRXYZ);
    addTag(MakeSig("gXYZ"), tagGXYZ);
    addTag(MakeSig("bXYZ"), tagBXYZ);

    // rTRC gets its own offset
    uint32_t trcOffset = currentOffset;
    uint32_t trcSize = (uint32_t)tagTRC.size();
    addTag(MakeSig("rTRC"), tagTRC);

    // gTRC and bTRC share the same data as rTRC
    addSharedTag(MakeSig("gTRC"), trcOffset, trcSize);
    addSharedTag(MakeSig("bTRC"), trcOffset, trcSize);

    addTag(MakeSig("chad"), tagChad);
    addTag(MakeSig("lumi"), tagLumi);
    addTag(MakeSig("MHC2"), tagMHC2);

    uint32_t profileSize = currentOffset;

    // ========================================================================
    // Write the profile
    // ========================================================================

    outData.resize(profileSize, 0);

    // --- ICC Header (128 bytes) ---
    WriteBE32(outData, 0, profileSize);         // Profile size
    WriteBE32(outData, 4, MakeSig("MSFT"));     // Preferred CMM type
    WriteBE32(outData, 8, 0x04400000);          // Profile version 4.4.0.0
    WriteBE32(outData, 12, MakeSig("mntr"));    // Device class: monitor
    WriteBE32(outData, 16, MakeSig("RGB "));    // Color space: RGB
    WriteBE32(outData, 20, MakeSig("XYZ "));    // PCS: XYZ

    // Date/time: current time
    SYSTEMTIME st;
    GetSystemTime(&st);
    WriteBE16(outData, 24, st.wYear);
    WriteBE16(outData, 26, st.wMonth);
    WriteBE16(outData, 28, st.wDay);
    WriteBE16(outData, 30, st.wHour);
    WriteBE16(outData, 32, st.wMinute);
    WriteBE16(outData, 34, st.wSecond);

    WriteBE32(outData, 36, MakeSig("acsp"));    // File signature (always 'acsp')
    WriteBE32(outData, 40, MakeSig("MSFT"));    // Primary platform: Microsoft
    WriteBE32(outData, 44, 0);                  // Profile flags
    WriteBE32(outData, 48, 0);                  // Device manufacturer
    WriteBE32(outData, 52, 0);                  // Device model
    // Device attributes (8 bytes)
    WriteBE32(outData, 56, 0);
    WriteBE32(outData, 60, 0);
    WriteBE32(outData, 64, 3);                  // Rendering intent: absolute colorimetric (matches MHC2Gen)

    // PCS illuminant (D50 as s15Fixed16)
    WriteBE32(outData, 68, (uint32_t)FloatToS15Fixed16(g_d50XYZ[0]));
    WriteBE32(outData, 72, (uint32_t)FloatToS15Fixed16(g_d50XYZ[1]));
    WriteBE32(outData, 76, (uint32_t)FloatToS15Fixed16(g_d50XYZ[2]));

    WriteBE32(outData, 80, MakeSig("MSFT"));    // Profile creator

    // Profile ID (bytes 84-99) - computed after full profile is built
    // (set to zero for now, computed below)

    // --- Tag Table ---
    size_t tableOffset = headerSize;
    WriteBE32(outData, tableOffset, numTags);
    for (int i = 0; i < numTags; i++) {
        size_t entryOffset = tableOffset + 4 + i * 12;
        WriteBE32(outData, entryOffset, tags[i].sig);
        WriteBE32(outData, entryOffset + 4, tags[i].offset);
        WriteBE32(outData, entryOffset + 8, tags[i].size);
    }

    // --- Tag Data ---
    auto writeTagData = [&](const TagEntry& entry, const std::vector<uint8_t>& data) {
        if (entry.offset + data.size() <= outData.size()) {
            memcpy(outData.data() + entry.offset, data.data(), data.size());
        }
    };

    // Write each unique tag's data (skip shared tags which point to same offset)
    writeTagData(tags[0], tagDesc);
    writeTagData(tags[1], tagCprt);
    writeTagData(tags[2], tagWtpt);
    writeTagData(tags[3], tagRXYZ);
    writeTagData(tags[4], tagGXYZ);
    writeTagData(tags[5], tagBXYZ);
    writeTagData(tags[6], tagTRC);
    // tags[7] (gTRC) and tags[8] (bTRC) share data with tags[6] (rTRC) - already written
    writeTagData(tags[9], tagChad);
    writeTagData(tags[10], tagLumi);
    writeTagData(tags[11], tagMHC2);

    // --- Compute Profile ID (MD5 hash) ---
    // Per ICC spec: zero out bytes 44-47 (flags), 48-51 (manufacturer), 52-55 (model),
    // 56-63 (attributes), 64-67 (rendering intent), and 84-99 (profile ID) before hashing
    std::vector<uint8_t> hashInput = outData;
    memset(hashInput.data() + 44, 0, 4);   // flags
    memset(hashInput.data() + 48, 0, 4);   // manufacturer
    memset(hashInput.data() + 52, 0, 4);   // model
    memset(hashInput.data() + 56, 0, 8);   // attributes
    memset(hashInput.data() + 64, 0, 4);   // rendering intent
    memset(hashInput.data() + 84, 0, 16);  // profile ID

    uint8_t hash[16];
    if (ComputeMD5(hashInput.data(), hashInput.size(), hash)) {
        memcpy(outData.data() + 84, hash, 16);
    }

    std::cout << "MHC2 profile generated: " << profileSize << " bytes, "
              << numTags << " tags, LUT " << lutSize << " entries" << std::endl;

    return true;
}

// ============================================================================
// SECTION: Identity (neutral) MHC2 profile — see mhc.h
// ============================================================================

static const wchar_t kIdentityPrefixSlot[] = L"DesktopLUT_Display";  // keyed by settings slot
static const wchar_t kIdentityPrefixMon[] = L"DesktopLUT_Mon";       // fallback: monitor index
static const wchar_t kIdentitySuffixSdr[] = L"_SDR_Identity.icm";
static const wchar_t kIdentitySuffixHdr[] = L"_HDR_Identity.icm";

std::wstring MhcIdentityProfileName(int settingsSlot, int monitorIndex, bool isHDR) {
    const bool bySlot = settingsSlot >= 0;
    const int key = bySlot ? settingsSlot : (monitorIndex < 0 ? 0 : monitorIndex);
    return std::wstring(bySlot ? kIdentityPrefixSlot : kIdentityPrefixMon) + std::to_wstring(key)
         + (isHDR ? kIdentitySuffixHdr : kIdentitySuffixSdr);
}

bool IsMhcIdentityProfileName(const std::wstring& name, bool* outIsHDR) {
    const size_t suffixLen = wcslen(kIdentitySuffixSdr);  // both suffixes are the same length
    size_t prefixLen = 0;
    for (const wchar_t* prefix : { kIdentityPrefixSlot, kIdentityPrefixMon }) {
        const size_t len = wcslen(prefix);
        if (name.size() > len && name.compare(0, len, prefix) == 0) { prefixLen = len; break; }
    }
    if (prefixLen == 0) return false;
    if (name.size() <= prefixLen + suffixLen) return false;          // needs >= 1 key digit
    const std::wstring suffix = name.substr(name.size() - suffixLen);
    bool isHDR;
    if (suffix == kIdentitySuffixHdr) isHDR = true;
    else if (suffix == kIdentitySuffixSdr) isHDR = false;
    else return false;
    for (size_t i = prefixLen; i < name.size() - suffixLen; i++)
        if (name[i] < L'0' || name[i] > L'9') return false;
    if (outIsHDR) *outIsHDR = isHDR;
    return true;
}

float MhcReportedPeakNits(const MHC2ProfileParams& params) {
    return (std::isfinite(params.reportedPeakNits) && params.reportedPeakNits > 0.0f) ? params.reportedPeakNits
                                                                                       : params.peakNits;
}

float MhcLumiNits(const MHC2ProfileParams& params) {
    const float reported = MhcReportedPeakNits(params);
    if (std::isfinite(params.reportedPeakNits) && params.reportedPeakNits > 0.0f) return reported;   // the bypass
    if (!std::isfinite(params.fullFrameNits) || !(params.fullFrameNits > 0.0f)) return reported;
    return (std::min)(params.fullFrameNits, reported);
}

MHC2ProfileParams BuildIdentityMHC2Params(bool isHDR, float peakNits, const std::wstring& monitorName) {
    MHC2ProfileParams params;                 // defaults: every correction off
    params.monitorName = monitorName;
    params.isHDR = isHDR;
    params.primariesEnabled = false;          // display := src ⇒ identity matrix (conjugates to identity)
    params.grayscaleEnabled = false;
    params.grayscale.enabled = false;         // identity 1D LUTs (GenerateMHC2LUT_*_Channel pass-through)
    params.grayscale.use24Gamma = false;      // SDR TRC tag = the 2.2 power law (owner's rule)
    params.hasPerChannelTRC = false;
    params.hasPrecomputedCorrection = false;
    params.desktopGammaEnabled = false;
    params.correctionGrayscaleEnabled = false;
    params.correctionGrayscale.enabled = false;
    if (isHDR && peakNits > 0.0f && std::isfinite(peakNits)) params.peakNits = peakNits;
    return params;
}

MHC2ProfileParams BuildIdentityStandInMHC2Params(bool isHDR, float peakNits, float fullFrameNits,
                                                 const std::wstring& monitorName) {
    MHC2ProfileParams params = BuildIdentityMHC2Params(isHDR, peakNits, monitorName);
    params.fullFrameNits = isHDR ? fullFrameNits : 0.0f;   // MhcLumiNits refuses a bad number / one above the peak
    return params;
}

bool WriteMHC2Profile(const std::vector<uint8_t>& data, const std::wstring& filePath) {
    std::ofstream file(filePath, std::ios::binary);
    if (!file.is_open()) {
        std::wcerr << L"MHC2: Failed to open file for writing: " << filePath << std::endl;
        return false;
    }

    file.write(reinterpret_cast<const char*>(data.data()), data.size());
    file.close();

    if (!file.good()) {
        std::wcerr << L"MHC2: Write error: " << filePath << std::endl;
        return false;
    }

    std::wcout << L"MHC2 profile written: " << filePath << std::endl;
    return true;
}
