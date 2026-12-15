#include "doctest.h"
#include "mhc.h"
#include "mhc_internal.h"   // MatInv3, MatVecMul3 (shared inline helpers)
#include "color.h"
#include "gui_mhc.h"       // MhcProfileMetadataPeakNits (identity-profile metadata)
#include <cmath>
#include <algorithm>
#include <fstream>
#include <cstring>

struct TempFile {
    std::wstring path;
    TempFile(const wchar_t* name) : path(name) {}
    ~TempFile() { _wremove(path.c_str()); }
    const wchar_t* c_str() const { return path.c_str(); }
};

static constexpr DisplayPrimariesData kSRGB   = {0.6400f, 0.3300f, 0.3000f, 0.6000f, 0.1500f, 0.0600f, 0.3127f, 0.3290f};
static constexpr DisplayPrimariesData kBT2020 = {0.7080f, 0.2920f, 0.1700f, 0.7970f, 0.1310f, 0.0460f, 0.3127f, 0.3290f};
static constexpr DisplayPrimariesData kP3D65  = {0.6800f, 0.3200f, 0.2650f, 0.6900f, 0.1500f, 0.0600f, 0.3127f, 0.3290f};

// Test-local replicas of mhc_icc.cpp's (static) NPM builder and 3x3 multiply, so the MHC2 basis
// round-trip checks below don't depend on internals. tBuildRGBtoXYZ mirrors BuildRGBtoXYZ exactly.
static void tMatMul3(const float a[9], const float b[9], float out[9]) {
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++)
            out[i * 3 + j] = a[i * 3 + 0] * b[0 * 3 + j] +
                             a[i * 3 + 1] * b[1 * 3 + j] +
                             a[i * 3 + 2] * b[2 * 3 + j];
}
static void tXyToXYZ(float x, float y, float XYZ[3]) {
    if (y < 1e-6f) y = 1e-6f;
    XYZ[0] = x / y; XYZ[1] = 1.0f; XYZ[2] = (1.0f - x - y) / y;
}
static bool tBuildRGBtoXYZ(const DisplayPrimariesData& p, float out[9]) {
    float r[3], g[3], b[3], w[3];
    tXyToXYZ(p.Rx, p.Ry, r); tXyToXYZ(p.Gx, p.Gy, g);
    tXyToXYZ(p.Bx, p.By, b); tXyToXYZ(p.Wx, p.Wy, w);
    float prim[9] = { r[0], g[0], b[0], r[1], g[1], b[1], r[2], g[2], b[2] };
    float primInv[9];
    if (!MatInv3(prim, primInv)) return false;
    float S[3]; MatVecMul3(primInv, w, S);
    out[0] = r[0] * S[0]; out[1] = g[0] * S[1]; out[2] = b[0] * S[2];
    out[3] = r[1] * S[0]; out[4] = g[1] * S[1]; out[5] = b[1] * S[2];
    out[6] = r[2] * S[0]; out[7] = g[2] * S[1]; out[8] = b[2] * S[2];
    return true;
}
// Extract the 3x3 from a 3x4 row-major MHC2 matrix (4th column dropped).
static void tExtract3x3(const float mhc[12], float out[9]) {
    out[0] = mhc[0]; out[1] = mhc[1];  out[2] = mhc[2];
    out[3] = mhc[4]; out[4] = mhc[5];  out[5] = mhc[6];
    out[6] = mhc[8]; out[7] = mhc[9];  out[8] = mhc[10];
}

// ============================================================================
// Binary Format Helpers
// ============================================================================

TEST_CASE("s15Fixed16: known values") {
    CHECK(FloatToS15Fixed16(1.0f) == 65536);
    CHECK(FloatToS15Fixed16(0.5f) == 32768);
    CHECK(FloatToS15Fixed16(-1.0f) == -65536);
    CHECK(FloatToS15Fixed16(0.0f) == 0);
}

TEST_CASE("s15Fixed16: round-trip") {
    float testValues[] = {-2.0f, -1.0f, -0.5f, 0.0f, 0.25f, 0.5f, 1.0f, 1.5f, 2.0f};
    for (float v : testValues) {
        int32_t fixed = FloatToS15Fixed16(v);
        // Write to bytes in big-endian
        uint8_t bytes[4];
        bytes[0] = (uint8_t)(fixed >> 24);
        bytes[1] = (uint8_t)(fixed >> 16);
        bytes[2] = (uint8_t)(fixed >> 8);
        bytes[3] = (uint8_t)(fixed);
        float readBack = ReadS15Fixed16(bytes);
        CHECK(readBack == doctest::Approx(v).epsilon(1.0f / 65536.0f));
    }
}

TEST_CASE("BE32: round-trip") {
    uint32_t val = 0x01020304;
    uint8_t bytes[4];
    bytes[0] = (uint8_t)(val >> 24);
    bytes[1] = (uint8_t)(val >> 16);
    bytes[2] = (uint8_t)(val >> 8);
    bytes[3] = (uint8_t)(val);
    CHECK(ReadBE32(bytes) == 0x01020304);
}

TEST_CASE("BE16: round-trip") {
    uint16_t val = 0x0102;
    uint8_t bytes[2];
    bytes[0] = (uint8_t)(val >> 8);
    bytes[1] = (uint8_t)(val);
    CHECK(ReadBE16(bytes) == 0x0102);
}

// ============================================================================
// sRGB Transfer Functions
// ============================================================================

TEST_CASE("sRGB EOTF: boundary values") {
    CHECK(SrgbEOTF(0.0f) == doctest::Approx(0.0f).epsilon(1e-7));
    CHECK(SrgbEOTF(1.0f) == doctest::Approx(1.0f).epsilon(1e-6));
    CHECK(SrgbEOTF(0.5f) == doctest::Approx(0.214f).epsilon(0.001));
}

TEST_CASE("sRGB EOTF: toe boundary") {
    CHECK(SrgbEOTF(0.04045f) == doctest::Approx(0.003131f).epsilon(1e-5));
}

TEST_CASE("sRGB OETF: boundary values") {
    CHECK(SrgbOETF(0.0f) == doctest::Approx(0.0f).epsilon(1e-7));
    CHECK(SrgbOETF(1.0f) == doctest::Approx(1.0f).epsilon(1e-6));
}

TEST_CASE("sRGB: round-trip EOTF/OETF") {
    for (int i = 0; i <= 10; i++) {
        float x = (float)i / 10.0f;
        CHECK(SrgbOETF(SrgbEOTF(x)) == doctest::Approx(x).epsilon(1e-5));
    }
}

TEST_CASE("PQ (mhc): round-trip EOTF/OETF") {
    for (int i = 0; i <= 10; i++) {
        float x = (float)i / 10.0f;
        if (x < 0.001f) continue;  // Skip near-zero (clamped)
        CHECK(PqOETF(PqEOTF(x)) == doctest::Approx(x).epsilon(1e-5));
    }
}

// ============================================================================
// MHC2 Matrix
// ============================================================================

TEST_CASE("MHC2 matrix: SDR identity") {
    float mhc[12];
    ComputeMHC2Matrix(kSRGB, kSRGB, false, mhc);
    // 3x3 part should be identity
    CHECK(mhc[0]  == doctest::Approx(1.0f).epsilon(1e-3));
    CHECK(mhc[1]  == doctest::Approx(0.0f).epsilon(1e-3));
    CHECK(mhc[2]  == doctest::Approx(0.0f).epsilon(1e-3));
    CHECK(mhc[4]  == doctest::Approx(0.0f).epsilon(1e-3));
    CHECK(mhc[5]  == doctest::Approx(1.0f).epsilon(1e-3));
    CHECK(mhc[6]  == doctest::Approx(0.0f).epsilon(1e-3));
    CHECK(mhc[8]  == doctest::Approx(0.0f).epsilon(1e-3));
    CHECK(mhc[9]  == doctest::Approx(0.0f).epsilon(1e-3));
    CHECK(mhc[10] == doctest::Approx(1.0f).epsilon(1e-3));
}

TEST_CASE("MHC2 matrix: HDR identity") {
    float mhc[12];
    ComputeMHC2Matrix(kBT2020, kBT2020, true, mhc);
    // Check all 12 elements: 3x3 identity + zero 4th column
    CHECK(mhc[0]  == doctest::Approx(1.0f).epsilon(1e-3));
    CHECK(mhc[1]  == doctest::Approx(0.0f).epsilon(1e-3));
    CHECK(mhc[2]  == doctest::Approx(0.0f).epsilon(1e-3));
    CHECK(mhc[3]  == 0.0f);
    CHECK(mhc[4]  == doctest::Approx(0.0f).epsilon(1e-3));
    CHECK(mhc[5]  == doctest::Approx(1.0f).epsilon(1e-3));
    CHECK(mhc[6]  == doctest::Approx(0.0f).epsilon(1e-3));
    CHECK(mhc[7]  == 0.0f);
    CHECK(mhc[8]  == doctest::Approx(0.0f).epsilon(1e-3));
    CHECK(mhc[9]  == doctest::Approx(0.0f).epsilon(1e-3));
    CHECK(mhc[10] == doctest::Approx(1.0f).epsilon(1e-3));
    CHECK(mhc[11] == 0.0f);
}

TEST_CASE("MHC2 matrix: HDR non-identity (BT2020→P3)") {
    float mhc[12];
    ComputeMHC2Matrix(kBT2020, kP3D65, true, mhc);
    // BT.2020 source, P3 display — not identity
    bool isIdentity = true;
    float id[12] = {1,0,0,0, 0,1,0,0, 0,0,1,0};
    for (int i = 0; i < 12; i++) {
        if (std::fabs(mhc[i] - id[i]) > 0.01f) { isIdentity = false; break; }
    }
    CHECK_FALSE(isIdentity);
    // Column 4 still zero
    CHECK(mhc[3] == 0.0f);
    CHECK(mhc[7] == 0.0f);
    CHECK(mhc[11] == 0.0f);
}

TEST_CASE("MHC2 matrix: SDR gamut expansion (P3)") {
    float mhc[12];
    ComputeMHC2Matrix(kSRGB, kP3D65, false, mhc);
    // Non-identity
    bool isIdentity = true;
    float id[12] = {1,0,0,0, 0,1,0,0, 0,0,1,0};
    for (int i = 0; i < 12; i++) {
        if (std::fabs(mhc[i] - id[i]) > 0.01f) { isIdentity = false; break; }
    }
    CHECK_FALSE(isIdentity);
}

TEST_CASE("MHC2 matrix: column 4 always zero") {
    float mhc[12];
    ComputeMHC2Matrix(kSRGB, kP3D65, false, mhc);
    CHECK(mhc[3] == 0.0f);
    CHECK(mhc[7] == 0.0f);
    CHECK(mhc[11] == 0.0f);
}

TEST_CASE("MHC2 matrix: singular fallback") {
    DisplayPrimariesData degenerate = {0, 0, 0, 0, 0, 0, 0.3127f, 0.3290f};
    float mhc[12];
    ComputeMHC2Matrix(degenerate, degenerate, false, mhc);
    CHECK(mhc[0]  == doctest::Approx(1.0f).epsilon(1e-6));
    CHECK(mhc[5]  == doctest::Approx(1.0f).epsilon(1e-6));
    CHECK(mhc[10] == doctest::Approx(1.0f).epsilon(1e-6));
}

TEST_CASE("MHC2 matrix: SDR emitted as XYZ-basis adjustment, round-trips to intended RGB->RGB") {
    // SDR_MHC2_XYZ_BASIS_BUG.md: Windows consumes the SDR MHC2 tag as a CIEXYZ XYZ->XYZ adjustment,
    // composing SrcRGBtoXYZ * Adjust * XYZtoTgtRGB; for src=tgt=sRGB the as-applied transform is
    // inv(S)*Memit*S. The emitted matrix must therefore reconstruct the intended RGB->RGB gamut map
    // inv(displayToXYZ)*srcToXYZ once that wrap is undone. (Regression guard for the basis conjugation.)
    float mhc[12];
    ComputeMHC2Matrix(kSRGB, kP3D65, false, mhc);  // SDR sRGB->P3 gamut map
    float Memit[9]; tExtract3x3(mhc, Memit);

    float S[9], Sinv[9];
    REQUIRE(tBuildRGBtoXYZ(kSRGB, S));     // S = sRGB@D65 NPM (the spec-mandated wrap basis)
    REQUIRE(MatInv3(S, Sinv));
    float tmp[9], applied[9];
    tMatMul3(Sinv, Memit, tmp);            // inv(S) * Memit
    tMatMul3(tmp, S, applied);             // (inv(S)*Memit) * S  == as Windows applies it

    float pDisp[9], pDispInv[9], pSrc[9], intended[9];
    REQUIRE(tBuildRGBtoXYZ(kP3D65, pDisp));
    REQUIRE(MatInv3(pDisp, pDispInv));
    REQUIRE(tBuildRGBtoXYZ(kSRGB, pSrc));
    tMatMul3(pDispInv, pSrc, intended);    // intended RGB->RGB transform

    for (int i = 0; i < 9; i++)
        CHECK(applied[i] == doctest::Approx(intended[i]).epsilon(2e-3));
    // The emitted matrix is genuinely in the XYZ basis, not the raw RGB->RGB matrix.
    CHECK(std::fabs(Memit[0] - intended[0]) > 1e-3f);
}

// As Windows applies an MHC2 tag in basis B (row-major 3x3): inv(B) * Memit * B.
static void tAsApplied(const DisplayPrimariesData& basis, const float Memit[9], float out[9]) {
    float B[9], Binv[9], tmp[9];
    REQUIRE(tBuildRGBtoXYZ(basis, B));
    REQUIRE(MatInv3(B, Binv));
    tMatMul3(Binv, Memit, tmp);
    tMatMul3(tmp, B, out);
}
// Intended RGB->RGB transform inv(displayToXYZ) * srcToXYZ.
static void tIntended(const DisplayPrimariesData& src, const DisplayPrimariesData& disp, float out[9]) {
    float pDisp[9], pDispInv[9], pSrc[9];
    REQUIRE(tBuildRGBtoXYZ(disp, pDisp));
    REQUIRE(MatInv3(pDisp, pDispInv));
    REQUIRE(tBuildRGBtoXYZ(src, pSrc));
    tMatMul3(pDispInv, pSrc, out);
}

// PA32UCXR HW case 2026-09-23: native primaries, measured native white 0.3257/0.3275 -> D65.
// GenerateMHC2Profile's HDR native-src path: src = native primaries + D65, display = native + native white.
static constexpr DisplayPrimariesData kPaNativeD65 = {0.6926f, 0.3030f, 0.1809f, 0.7510f, 0.1521f, 0.0649f, 0.3127f, 0.3290f};
static constexpr DisplayPrimariesData kPaNative    = {0.6926f, 0.3030f, 0.1809f, 0.7510f, 0.1521f, 0.0649f, 0.3257f, 0.3275f};

TEST_CASE("MHC2 matrix: HDR emitted as BT.2020 XYZ-basis adjustment, round-trips to intended RGB->RGB") {
    // HDR MHC2 is consumed like SDR's: as-applied inv(B)*Memit*B with B = BT.2020@D65 (HW root
    // cause 2026-09-23). The emitted tag must reconstruct the intended RGB->RGB transform once that
    // wrap is undone — here a genuinely non-diagonal BT.2020->P3 map (legacy BT.2020-src path).
    float mhc[12];
    float asApplied9[9];
    ComputeMHC2Matrix(kBT2020, kP3D65, true, mhc, nullptr, asApplied9);
    float Memit[9]; tExtract3x3(mhc, Memit);

    float applied[9], intended[9];
    tAsApplied(kBT2020, Memit, applied);
    tIntended(kBT2020, kP3D65, intended);
    for (int i = 0; i < 9; i++) {
        CHECK(applied[i] == doctest::Approx(intended[i]).epsilon(2e-3));
        CHECK(asApplied9[i] == doctest::Approx(intended[i]).epsilon(1e-4));  // outAsAppliedRGB = pre-conjugation
    }
    // The emitted matrix is genuinely in the XYZ basis, not the raw RGB->RGB matrix.
    CHECK(std::fabs(Memit[0] - intended[0]) > 1e-3f);
    CHECK(mhc[3] == 0.0f);
    CHECK(mhc[7] == 0.0f);
    CHECK(mhc[11] == 0.0f);
}

TEST_CASE("MHC2 matrix: HDR native white move keeps pure red pure (PA32UCXR 2026-09-23)") {
    float mhc[12];
    float asApplied9[9];
    ComputeMHC2Matrix(kPaNativeD65, kPaNative, true, mhc, nullptr, asApplied9);
    float Memit[9]; tExtract3x3(mhc, Memit);

    // Intended = same primaries, white-only move => a pure diagonal of per-channel gains.
    float intended[9];
    tIntended(kPaNativeD65, kPaNative, intended);
    CHECK(intended[0] == doctest::Approx(0.9155f).epsilon(2e-3));
    CHECK(intended[4] == doctest::Approx(1.0341f).epsilon(2e-3));
    CHECK(intended[8] == doctest::Approx(1.0286f).epsilon(2e-3));
    for (int i : {1, 2, 3, 5, 6, 7}) CHECK(std::fabs(intended[i]) < 1e-5f);

    // As Windows applies the emitted tag: exactly the diagonal (zero crosstalk).
    float applied[9];
    tAsApplied(kBT2020, Memit, applied);
    for (int i = 0; i < 9; i++) {
        CHECK(std::fabs(applied[i] - intended[i]) < 1e-4f);
        CHECK(std::fabs(asApplied9[i] - intended[i]) < 1e-5f);
    }

    // A pure-red drive stays pure red: no green/blue leak (the HW defect was ~5 % red->green).
    float red[3] = {1.0f, 0.0f, 0.0f}, out[3];
    MatVecMul3(applied, red, out);
    CHECK(out[0] == doctest::Approx(intended[0]).epsilon(1e-3));
    CHECK(std::fabs(out[1]) < 1e-4f);
    CHECK(std::fabs(out[2]) < 1e-4f);

    // White lands on D65 through the panel's native primaries+white (pre-refine prediction).
    float dispToXYZ[9], white[3] = {1.0f, 1.0f, 1.0f}, drive[3], XYZ[3];
    REQUIRE(tBuildRGBtoXYZ(kPaNative, dispToXYZ));
    MatVecMul3(applied, white, drive);
    MatVecMul3(dispToXYZ, drive, XYZ);
    float sum = XYZ[0] + XYZ[1] + XYZ[2];
    CHECK(std::fabs(XYZ[0] / sum - 0.3127f) < 2e-4f);
    CHECK(std::fabs(XYZ[1] / sum - 0.3290f) < 2e-4f);

    // Discrimination pin: the pre-fix DIRECT emission (tag = intended) reproduces the measured
    // defect — ~5 % red->green leak and a green-shifted pre-refine white (~0.3015/0.3386; the
    // measured refine round-1 greys were 0.298/0.340). So this test really guards the conjugation.
    float directApplied[9];
    tAsApplied(kBT2020, intended, directApplied);
    CHECK(directApplied[3] > 0.04f);                       // green row picks up red drive
    MatVecMul3(directApplied, white, drive);
    MatVecMul3(dispToXYZ, drive, XYZ);
    sum = XYZ[0] + XYZ[1] + XYZ[2];
    CHECK(XYZ[0] / sum == doctest::Approx(0.3015f).epsilon(2e-3));
    CHECK(XYZ[1] / sum == doctest::Approx(0.3386f).epsilon(2e-3));
    // ...and the emitted (conjugated) tag is therefore NOT the diagonal itself.
    CHECK(std::fabs(Memit[3]) > 0.04f);
}

TEST_CASE("MHC2 matrix: HDR identity inputs stay identity (native src, D65 both sides)") {
    // DLC's enter-neutral identity association: display primaries = native, display white = D65,
    // and the C++ HDR src = native + D65 => identity RGB->RGB, which conjugates to identity.
    float mhc[12];
    ComputeMHC2Matrix(kPaNativeD65, kPaNativeD65, true, mhc);
    float id[12] = {1,0,0,0, 0,1,0,0, 0,0,1,0};
    for (int i = 0; i < 12; i++) CHECK(std::fabs(mhc[i] - id[i]) < 1e-4f);
    // SDR identity likewise survives its sRGB conjugation.
    ComputeMHC2Matrix(kSRGB, kSRGB, false, mhc);
    for (int i = 0; i < 12; i++) CHECK(std::fabs(mhc[i] - id[i]) < 1e-4f);
}

TEST_CASE("ICC: HDR native-src profile serializes the BT.2020-conjugated MHC2 matrix") {
    // End to end through GenerateMHC2Profile's HDR native-src path (hdrNativeSrc = native primaries
    // + D65; display = native + measured native white): the serialized tag, applied the way Windows
    // applies it (inv(B2020)*M*B2020), is the diagonal white move with no crosstalk.
    MHC2ProfileParams params;
    params.monitorName = L"TestHDRConj";
    params.displayPrimaries = kPaNative;
    params.primariesEnabled = true;
    params.isHDR = true;
    params.peakNits = 1000.0f;

    std::vector<uint8_t> data;
    REQUIRE(GenerateMHC2Profile(params, data));
    const uint32_t MHC2_SIG = ((uint32_t)'M' << 24) | ((uint32_t)'H' << 16) | ((uint32_t)'C' << 8) | (uint32_t)'2';
    uint32_t tagCount = ReadBE32(data.data() + 128);
    uint32_t mhc2Offset = 0;
    for (uint32_t i = 0; i < tagCount; i++) {
        const uint8_t* e = data.data() + 132 + i * 12;
        if (ReadBE32(e) == MHC2_SIG) { mhc2Offset = ReadBE32(e + 4); break; }
    }
    REQUIRE(mhc2Offset != 0);
    const uint8_t* m = data.data() + mhc2Offset + 36;
    float tag12[12];
    for (int i = 0; i < 12; i++) tag12[i] = ReadS15Fixed16(m + i * 4);
    float tag9[9]; tExtract3x3(tag12, tag9);

    float applied[9], intended[9];
    tAsApplied(kBT2020, tag9, applied);
    tIntended(kPaNativeD65, kPaNative, intended);
    for (int i = 0; i < 9; i++) CHECK(std::fabs(applied[i] - intended[i]) < 5e-4f);
    for (int i : {1, 2, 3, 5, 6, 7}) CHECK(std::fabs(applied[i]) < 5e-4f);
}

// ============================================================================
// 1D LUT Generation (SDR)
// ============================================================================

TEST_CASE("SDR LUT: identity ramp (grayscale disabled)") {
    GrayscaleData gs = {};
    gs.enabled = false;
    gs.pointCount = 20;
    gs.initLinear();

    std::vector<float> lut(1024);
    GenerateMHC2LUT_SDR(gs, lut.data(), 1024);

    for (int i = 0; i < 1024; i++) {
        float expected = (float)i / 1023.0f;
        CHECK(lut[i] == doctest::Approx(expected).epsilon(0.001));
    }
}

TEST_CASE("SDR LUT: endpoint preservation") {
    GrayscaleData gs = {};
    gs.enabled = true;
    gs.pointCount = 20;
    gs.initLinear();

    std::vector<float> lut(1024);
    GenerateMHC2LUT_SDR(gs, lut.data(), 1024);

    CHECK(lut[0] == doctest::Approx(0.0f).epsilon(0.001));
    CHECK(lut[1023] == doctest::Approx(1.0f).epsilon(0.001));
}

TEST_CASE("SDR LUT: monotonicity") {
    GrayscaleData gs = {};
    gs.enabled = true;
    gs.pointCount = 20;
    gs.initLinear();

    std::vector<float> lut(1024);
    GenerateMHC2LUT_SDR(gs, lut.data(), 1024);

    for (int i = 1; i < 1024; i++) {
        CHECK(lut[i] >= lut[i - 1]);
    }
}

TEST_CASE("SDR LUT: 2.4 gamma changes output") {
    GrayscaleData gsNoGamma = {};
    gsNoGamma.enabled = false;
    gsNoGamma.pointCount = 20;
    gsNoGamma.initLinear();

    GrayscaleData gsGamma = gsNoGamma;
    gsGamma.enabled = true;
    gsGamma.use24Gamma = true;

    std::vector<float> lutNo(1024), lutYes(1024);
    GenerateMHC2LUT_SDR(gsNoGamma, lutNo.data(), 1024);
    GenerateMHC2LUT_SDR(gsGamma, lutYes.data(), 1024);

    // Midtone should differ
    bool differs = false;
    for (int i = 100; i < 900; i++) {
        if (std::fabs(lutNo[i] - lutYes[i]) > 0.001f) { differs = true; break; }
    }
    CHECK(differs);

    // 2.4 gamma darkens midtones: pow(L, 2.4/2.2) in linear domain
    // At midtone, 2.4 LUT should output lower values (darker signal)
    CHECK(lutYes[512] < lutNo[512]);
}

// ============================================================================
// 1D LUT Generation (HDR)
// ============================================================================

TEST_CASE("HDR LUT: identity ramp (grayscale disabled)") {
    GrayscaleData gs = {};
    gs.enabled = false;
    gs.pointCount = 20;
    gs.initLinearPQ();

    std::vector<float> lut(4096);
    GenerateMHC2LUT_HDR(gs, 10000.0f, lut.data(), 4096);

    for (int i = 0; i < 4096; i++) {
        float expected = (float)i / 4095.0f;
        CHECK(lut[i] == doctest::Approx(expected).epsilon(0.001));
    }
}

TEST_CASE("HDR LUT: endpoint preservation") {
    GrayscaleData gs = {};
    gs.enabled = true;
    gs.pointCount = 20;
    gs.initLinearPQ();

    std::vector<float> lut(4096);
    GenerateMHC2LUT_HDR(gs, 1000.0f, lut.data(), 4096);

    CHECK(lut[0] == doctest::Approx(0.0f).epsilon(0.001));
    CHECK(lut[4095] == doctest::Approx(1.0f).epsilon(0.001));
}

// ============================================================================
// Grayscale Evaluation
// ============================================================================

TEST_CASE("Grayscale SDR: linear response") {
    GrayscaleData gs = {};
    gs.enabled = true;
    gs.pointCount = 20;
    gs.initLinear();

    CHECK(EvalGrayscaleSDR(0.0f, gs) == doctest::Approx(0.0f).epsilon(1e-6));
    CHECK(EvalGrayscaleSDR(1.0f, gs) == doctest::Approx(1.0f).epsilon(0.01));
    CHECK(EvalGrayscaleSDR(0.25f, gs) == doctest::Approx(0.25f).epsilon(0.02));
}

TEST_CASE("Grayscale HDR: linear response") {
    GrayscaleData gs = {};
    gs.enabled = true;
    gs.pointCount = 20;
    gs.initLinearPQ();

    float pqPeak = 1.0f;
    CHECK(EvalGrayscaleHDR(0.0f, gs, pqPeak) == doctest::Approx(0.0f).epsilon(1e-6));
    CHECK(EvalGrayscaleHDR(pqPeak, gs, pqPeak) == doctest::Approx(pqPeak).epsilon(0.01));
}

TEST_CASE("Grayscale HDR: pointCount above internal table does not collapse highlights") {
    GrayscaleData gs = {};
    gs.enabled = true;
    gs.pointCount = 40;  // Malformed IPC payload; runtime table is fixed at 32.
    for (int i = 0; i < 32; ++i) {
        float t = (float)i / 31.0f;
        gs.points[i] = t;
        gs.pointsR[i] = t;
        gs.pointsG[i] = t;
        gs.pointsB[i] = t;
    }

    float pqPeak = 1.0f;
    CHECK(EvalGrayscaleHDR(pqPeak, gs, pqPeak) == doctest::Approx(pqPeak).epsilon(0.01));
    CHECK(EvalGrayscaleHDR_Channel(pqPeak, gs, pqPeak, 0) == doctest::Approx(pqPeak).epsilon(0.01));
    CHECK(EvalGrayscaleHDR_Channel(pqPeak, gs, pqPeak, 1) == doctest::Approx(pqPeak).epsilon(0.01));
    CHECK(EvalGrayscaleHDR_Channel(pqPeak, gs, pqPeak, 2) == doctest::Approx(pqPeak).epsilon(0.01));
}

TEST_CASE("Grayscale SDR: non-linear correction") {
    GrayscaleData gs = {};
    gs.enabled = true;
    gs.pointCount = 20;
    gs.initLinear();
    // Darken midpoint
    gs.points[10] = gs.points[10] * 0.8f;

    float uncorrected = 0.25f;  // In the affected range
    float result = EvalGrayscaleSDR(uncorrected, gs);
    // Should differ from identity (correction applied)
    CHECK(result != doctest::Approx(uncorrected).epsilon(0.001));
    CHECK(std::isfinite(result));
    CHECK(result >= 0.0f);
    CHECK(result <= 1.0f);
}

TEST_CASE("Grayscale HDR: above peak extrapolation") {
    GrayscaleData gs = {};
    gs.enabled = true;
    gs.pointCount = 20;
    gs.initLinearPQ();

    float pqPeak = 0.5f;
    float result = EvalGrayscaleHDR(0.7f, gs, pqPeak);
    CHECK(std::isfinite(result));
    CHECK(result > 0.0f);
}

// T1.7 (owner decision 2026-10-07): above the peak the top point's LINEAR gain is held — no clip, no PQ-domain
// scaling (top * pq used to take 10000 nits to ~7700 for a 0.97 top point), continuous at the peak.
TEST_CASE("Grayscale HDR: above the peak the top point's linear gain is held") {
    const float pqPeak = PqOETF(1000.0f / 10000.0f);
    GrayscaleData gs = {};
    gs.enabled = true;
    gs.pointCount = 20;
    gs.initLinearPQ();   // identity: point i = i / (N - 1)
    for (int i = 0; i < 20; i++) { gs.pointsR[i] = gs.points[i]; gs.pointsG[i] = gs.points[i]; gs.pointsB[i] = gs.points[i]; }

    SUBCASE("an identity curve stays identity above the peak") {
        for (float nits : { 1200.0f, 2000.0f, 4000.0f, 10000.0f }) {
            const float pq = PqOETF(nits / 10000.0f);
            CHECK(EvalGrayscaleHDR(pq, gs, pqPeak) == doctest::Approx(pq).epsilon(1e-5));
            CHECK(EvalGrayscaleHDR_Channel(pq, gs, pqPeak, 1) == doctest::Approx(pq).epsilon(1e-5));
        }
    }
    SUBCASE("a top point of 0.97: every brighter pixel keeps the peak's gain") {
        gs.points[19] = 0.97f;
        gs.pointsR[19] = 0.97f;
        const float g = PqEOTF(0.97f * pqPeak) / PqEOTF(pqPeak);   // the peak's linear gain (< 1)
        REQUIRE(g < 1.0f);
        for (float nits : { 1500.0f, 4000.0f, 10000.0f }) {
            const float out = PqEOTF(EvalGrayscaleHDR(PqOETF(nits / 10000.0f), gs, pqPeak)) * 10000.0f;
            INFO(nits << " nits -> " << out);
            CHECK(out == doctest::Approx(nits * g).epsilon(2e-3));
            CHECK(out > 1000.0f);   // not clipped at the peak
        }
        // continuous at the peak: just below and just above agree
        const float below = EvalGrayscaleHDR_Channel(pqPeak * (1.0f - 1e-5f), gs, pqPeak, 0);
        const float above = EvalGrayscaleHDR_Channel(pqPeak * (1.0f + 1e-5f), gs, pqPeak, 0);
        CHECK(above == doctest::Approx(below).epsilon(1e-4));
    }
}

// ============================================================================
// TRC Inversion
// ============================================================================

TEST_CASE("InvertTRC: identity TRC") {
    std::vector<float> trc(256);
    for (int i = 0; i < 256; i++) trc[i] = (float)i / 255.0f;

    CHECK(InvertTRC(trc, 0.5f) == doctest::Approx(0.5f).epsilon(0.01));
    CHECK(InvertTRC(trc, 0.0f) == doctest::Approx(0.0f).epsilon(0.01));
    CHECK(InvertTRC(trc, 1.0f) == doctest::Approx(1.0f).epsilon(0.01));
}

TEST_CASE("InvertTRC: gamma 2.2 TRC") {
    std::vector<float> trc(256);
    for (int i = 0; i < 256; i++) trc[i] = powf((float)i / 255.0f, 2.2f);

    float result = InvertTRC(trc, 0.5f);
    float expected = powf(0.5f, 1.0f / 2.2f);
    CHECK(result == doctest::Approx(expected).epsilon(0.01));
}

TEST_CASE("InvertTRC: 2-entry TRC (minimum)") {
    std::vector<float> trc = { 0.0f, 1.0f };
    CHECK(InvertTRC(trc, 0.0f) == doctest::Approx(0.0f).epsilon(0.01));
    CHECK(InvertTRC(trc, 1.0f) == doctest::Approx(1.0f).epsilon(0.01));
    CHECK(InvertTRC(trc, 0.5f) == doctest::Approx(0.5f).epsilon(0.02));
}

TEST_CASE("InvertTRC: 4096-entry TRC (HDR-sized)") {
    std::vector<float> trc(4096);
    for (int i = 0; i < 4096; i++) trc[i] = powf((float)i / 4095.0f, 2.2f);

    float result = InvertTRC(trc, 0.5f);
    float expected = powf(0.5f, 1.0f / 2.2f);
    CHECK(result == doctest::Approx(expected).epsilon(0.005));
}

TEST_CASE("InvertTRC: target below TRC minimum") {
    std::vector<float> trc(256);
    for (int i = 0; i < 256; i++) trc[i] = 0.1f + 0.9f * ((float)i / 255.0f);
    // trc[0] = 0.1, target = 0.0 → should return ~0
    float result = InvertTRC(trc, 0.0f);
    CHECK(result >= 0.0f);
    CHECK(result < 0.05f);
}

TEST_CASE("InvertTRC: steep TRC (gamma 4.0)") {
    std::vector<float> trc(256);
    for (int i = 0; i < 256; i++) trc[i] = powf((float)i / 255.0f, 4.0f);
    float result = InvertTRC(trc, 0.5f);
    float expected = powf(0.5f, 1.0f / 4.0f);  // = 0.8409
    CHECK(result == doctest::Approx(expected).epsilon(0.02));
}

TEST_CASE("InvertTRC: flat segment (constant TRC region)") {
    std::vector<float> trc(256);
    for (int i = 0; i < 256; i++) {
        float t = (float)i / 255.0f;
        if (t < 0.3f) trc[i] = t * (0.5f / 0.3f);
        else if (t < 0.7f) trc[i] = 0.5f;
        else trc[i] = 0.5f + (t - 0.7f) * (0.5f / 0.3f);
    }
    float result = InvertTRC(trc, 0.5f);
    CHECK(result >= 0.25f);
    CHECK(result <= 0.75f);
    CHECK(std::isfinite(result));
}

TEST_CASE("InvertTRC: target above TRC maximum") {
    std::vector<float> trc(256);
    for (int i = 0; i < 256; i++) trc[i] = 0.8f * ((float)i / 255.0f);
    // trc[255] = 0.8, target = 1.0 → should return ~1.0
    float result = InvertTRC(trc, 1.0f);
    CHECK(result >= 0.9f);
    CHECK(result <= 1.0f);
}

// ============================================================================
// ICC Profile Generation & Read-Back
// ============================================================================

TEST_CASE("ICC: generate and verify header") {
    MHC2ProfileParams params;
    params.monitorName = L"TestMonitor";
    params.displayPrimaries = kSRGB;
    params.primariesEnabled = false;
    params.grayscaleEnabled = false;
    params.isHDR = false;

    std::vector<uint8_t> data;
    REQUIRE(GenerateMHC2Profile(params, data));

    // Check minimum size
    CHECK(data.size() > 132);

    // Check ICC signature at offset 36 = "acsp"
    CHECK(data[36] == 'a');
    CHECK(data[37] == 'c');
    CHECK(data[38] == 's');
    CHECK(data[39] == 'p');

    // Profile size in header should match actual size
    uint32_t profileSize = ReadBE32(data.data());
    CHECK(profileSize == data.size());
}

TEST_CASE("ICC: tag count >= 12") {
    MHC2ProfileParams params;
    params.monitorName = L"TestMonitor";
    params.displayPrimaries = kSRGB;
    params.primariesEnabled = false;
    params.grayscaleEnabled = false;
    params.isHDR = false;

    std::vector<uint8_t> data;
    REQUIRE(GenerateMHC2Profile(params, data));

    uint32_t tagCount = ReadBE32(data.data() + 128);
    CHECK(tagCount >= 12);
}

TEST_CASE("ICC: profile ID is non-zero (MD5)") {
    MHC2ProfileParams params;
    params.monitorName = L"TestMonitor";
    params.displayPrimaries = kSRGB;
    params.primariesEnabled = false;
    params.grayscaleEnabled = false;
    params.isHDR = false;

    std::vector<uint8_t> data;
    REQUIRE(GenerateMHC2Profile(params, data));

    // Profile ID at offset 84 (16 bytes)
    bool allZero = true;
    for (int i = 84; i < 100; i++) {
        if (data[i] != 0) { allZero = false; break; }
    }
    CHECK_FALSE(allZero);
}

TEST_CASE("ICC: generate then read round-trip") {
    MHC2ProfileParams params;
    params.monitorName = L"TestMonitor";
    params.displayPrimaries = kP3D65;
    params.primariesEnabled = true;
    params.grayscaleEnabled = false;
    params.isHDR = false;

    std::vector<uint8_t> data;
    REQUIRE(GenerateMHC2Profile(params, data));

    // Write to temp file
    TempFile tmp(L"_test_roundtrip.icm");
    {
        std::ofstream f(tmp.path, std::ios::binary);
        f.write(reinterpret_cast<const char*>(data.data()), data.size());
    }

    ICCProfileData icc;
    bool ok = ReadICCProfile(tmp.path, icc);

    REQUIRE(ok);
    // ReadICCProfile extracts primaries via chrm tag or rXYZ/gXYZ/bXYZ
    // The profile was generated with sRGB colorants for SDR,
    // so extracted primaries should be close to sRGB (the wire primaries)
    CHECK(icc.hasPrimaries);
    CHECK(icc.primaries.Rx == doctest::Approx(0.64f).epsilon(0.02));
    CHECK(icc.primaries.Gy == doctest::Approx(0.60f).epsilon(0.02));
    // Also verify TRC was extracted
    CHECK(icc.hasTRC);
    CHECK(icc.trcR.size() >= 256);
}

TEST_CASE("ICC: parametric curve type 3 (para) extraction") {
    // Build a minimal ICC whose rTRC/gTRC/bTRC are parametric type-3 curves and verify the
    // extracted TRC follows the ICC SPEC formula:  Y = (aX+b)^g for X >= d, else Y = c*X.
    // Params g=2, a=1, b=0, c=0.1, d=0.5  ->  upper = X^2, lower = 0.1*X, max (at X=1) = 1.
    // The old code applied a type-4-shaped formula with c/e swapped and read 7 params from a
    // 5-param tag, so this case would have failed (spurious +c on the upper segment, garbage
    // lower segment). max==1.0 so the reader's normalizeTRC leaves the curve unchanged.
    auto putBE32 = [](std::vector<uint8_t>& v, uint32_t x) {
        v.push_back((uint8_t)(x >> 24)); v.push_back((uint8_t)(x >> 16));
        v.push_back((uint8_t)(x >> 8));  v.push_back((uint8_t)x);
    };
    auto putBE16 = [](std::vector<uint8_t>& v, uint16_t x) {
        v.push_back((uint8_t)(x >> 8)); v.push_back((uint8_t)x);
    };
    auto putFixed = [&](std::vector<uint8_t>& v, float f) { putBE32(v, (uint32_t)FloatToS15Fixed16(f)); };

    const uint32_t tagDataOffset = 168;     // 128 header + 4 count + 3*12 table
    const uint32_t paraSize = 12 + 5 * 4;   // 'para'+reserved+funcType+reserved + 5 params = 32

    std::vector<uint8_t> icc(128, 0);       // header
    icc[36] = 'a'; icc[37] = 'c'; icc[38] = 's'; icc[39] = 'p';  // 'acsp' signature
    putBE32(icc, 3);                        // tag count
    const char* sigs[3] = { "rTRC", "gTRC", "bTRC" };
    for (int t = 0; t < 3; t++) {
        for (int k = 0; k < 4; k++) icc.push_back((uint8_t)sigs[t][k]);
        putBE32(icc, tagDataOffset);        // all three share the same para data
        putBE32(icc, paraSize);
    }
    REQUIRE(icc.size() == tagDataOffset);
    icc.push_back('p'); icc.push_back('a'); icc.push_back('r'); icc.push_back('a');
    putBE32(icc, 0);            // reserved
    putBE16(icc, 3);           // funcType 3
    putBE16(icc, 0);           // reserved
    putFixed(icc, 2.0f);       // g
    putFixed(icc, 1.0f);       // a
    putFixed(icc, 0.0f);       // b
    putFixed(icc, 0.1f);       // c
    putFixed(icc, 0.5f);       // d
    uint32_t sz = (uint32_t)icc.size();
    icc[0] = (uint8_t)(sz >> 24); icc[1] = (uint8_t)(sz >> 16);
    icc[2] = (uint8_t)(sz >> 8);  icc[3] = (uint8_t)sz;  // profile size field

    TempFile tmp(L"_test_para_type3.icm");
    {
        std::ofstream f(tmp.path, std::ios::binary);
        f.write(reinterpret_cast<const char*>(icc.data()), icc.size());
    }

    ICCProfileData out;
    REQUIRE(ReadICCProfile(tmp.path, out));
    REQUIRE(out.hasTRC);
    REQUIRE(out.trcR.size() == 256);

    // Lower segment (X < 0.5): Y = c*X = 0.1*X
    CHECK(out.trcR[0]  == doctest::Approx(0.0f).epsilon(0.01));
    CHECK(out.trcR[64] == doctest::Approx(0.1f * (64.0f / 255.0f)).epsilon(0.02));
    // Upper segment (X >= 0.5): Y = X^2
    CHECK(out.trcR[200] == doctest::Approx(std::pow(200.0f / 255.0f, 2.0f)).epsilon(0.01));
    CHECK(out.trcR[255] == doctest::Approx(1.0f).epsilon(0.01));
}

TEST_CASE("ICC: MHC2 tag matrix serialization") {
    // Locate the MHC2 tag in the generated profile and verify the 3x4 matrix was serialized
    // exactly as ComputeMHC2Matrix produced it. The MHC2 tag — the product's core artifact —
    // was previously never parsed back by any test, so a wrong tag-relative offset, byte order,
    // s15Fixed16 scaling, matrix transpose, or sign error would have passed the whole suite.
    MHC2ProfileParams params;
    params.monitorName = L"TestMHC2";
    params.displayPrimaries = kBT2020;     // non-identity: SDR wire (sRGB) != display (BT.2020)
    params.primariesEnabled = true;
    params.grayscaleEnabled = false;
    params.isHDR = false;

    // GenerateMHC2Profile uses sRGB as the SDR source/wire primaries and no WB gains here.
    float expected[12];
    ComputeMHC2Matrix(kSRGB, kBT2020, false, expected, nullptr);

    std::vector<uint8_t> data;
    REQUIRE(GenerateMHC2Profile(params, data));
    REQUIRE(data.size() > 168);

    // 'MHC2' fourcc as ReadBE32 (big-endian) sees it; MakeSig is internal to mhc.cpp.
    const uint32_t MHC2_SIG = ((uint32_t)'M' << 24) | ((uint32_t)'H' << 16) | ((uint32_t)'C' << 8) | (uint32_t)'2';
    uint32_t tagCount = ReadBE32(data.data() + 128);
    uint32_t mhc2Offset = 0;
    for (uint32_t i = 0; i < tagCount; i++) {
        const uint8_t* e = data.data() + 132 + i * 12;
        if (ReadBE32(e) == MHC2_SIG) { mhc2Offset = ReadBE32(e + 4); break; }
    }
    REQUIRE(mhc2Offset != 0);
    REQUIRE(ReadBE32(data.data() + mhc2Offset) == MHC2_SIG);

    // Matrix lives at tag-relative offset 36, 12 x s15Fixed16 big-endian. Margin is loose
    // enough to absorb any micro-difference in the sRGB source constant yet far tighter than
    // a transpose/sign/scaling error (the sRGB->BT.2020 matrix elements are O(0.1-1.6)).
    const uint8_t* m = data.data() + mhc2Offset + 36;
    for (int i = 0; i < 12; i++) {
        float serialized = ReadS15Fixed16(m + i * 4);
        CHECK(serialized == doctest::Approx(expected[i]).epsilon(0.02));
    }
}

TEST_CASE("ICC: HDR profile generation") {
    MHC2ProfileParams params;
    params.monitorName = L"TestHDR";
    params.displayPrimaries = kBT2020;
    params.primariesEnabled = true;
    params.grayscaleEnabled = true;
    params.grayscale.enabled = true;
    params.grayscale.pointCount = 20;
    params.grayscale.initLinearPQ();
    params.isHDR = true;
    params.peakNits = 1000.0f;

    std::vector<uint8_t> data;
    REQUIRE(GenerateMHC2Profile(params, data));
    CHECK(data.size() > 132);

    // ICC signature
    CHECK(data[36] == 'a');
    CHECK(data[39] == 'p');

    // Write to temp, read back
    TempFile tmp(L"_test_hdr_profile.icm");
    {
        std::ofstream f(tmp.path, std::ios::binary);
        f.write(reinterpret_cast<const char*>(data.data()), data.size());
    }
    ICCProfileData icc;
    REQUIRE(ReadICCProfile(tmp.path, icc));
    CHECK(icc.hasPrimaries);
    CHECK(icc.hasTRC);
}

static std::wstring FindRepoFileMhc(const wchar_t* relPath) {
    if (GetFileAttributesW(relPath) != INVALID_FILE_ATTRIBUTES) return relPath;
    wchar_t exe[MAX_PATH] = {};
    if (GetModuleFileNameW(nullptr, exe, MAX_PATH) > 0) {
        std::wstring dir(exe);
        for (int up = 0; up < 6; ++up) {
            size_t slash = dir.find_last_of(L"\\/");
            if (slash == std::wstring::npos) break;
            dir.resize(slash);
            std::wstring cand = dir + L"\\" + relPath;
            if (GetFileAttributesW(cand.c_str()) != INVALID_FILE_ATTRIBUTES) return cand;
        }
    }
    return relPath;
}

TEST_CASE("ICC: read SwapRedGreen.icm") {
    ICCProfileData icc;
    REQUIRE_MESSAGE(ReadICCProfile(FindRepoFileMhc(L"profiles\\test\\SwapRedGreen.icm"), icc),
                    "SwapRedGreen.icm fixture missing or unreadable");
    CHECK(icc.hasPrimaries);
}

TEST_CASE("ICC: read SurfacesRGB.icm") {
    ICCProfileData icc;
    REQUIRE_MESSAGE(ReadICCProfile(FindRepoFileMhc(L"profiles\\test\\SurfacesRGB.icm"), icc),
                    "SurfacesRGB.icm fixture missing or unreadable");
    CHECK(icc.hasPrimaries);
    // Primaries should be close to sRGB
    CHECK(icc.primaries.Rx == doctest::Approx(0.64f).epsilon(0.02));
    CHECK(icc.primaries.Gy == doctest::Approx(0.60f).epsilon(0.02));
}

TEST_CASE("ICC: invalid file (random bytes)") {
    TempFile tmp(L"_test_invalid.icm");
    {
        std::ofstream f(tmp.path, std::ios::binary);
        uint8_t junk[50] = {0xDE, 0xAD, 0xBE, 0xEF};
        f.write(reinterpret_cast<const char*>(junk), 50);
    }

    ICCProfileData icc;
    bool ok = ReadICCProfile(tmp.path, icc);

    CHECK_FALSE(ok);
}

TEST_CASE("ICC: file too small") {
    TempFile tmp(L"_test_small.icm");
    {
        std::ofstream f(tmp.path, std::ios::binary);
        uint8_t bytes[100] = {};
        f.write(reinterpret_cast<const char*>(bytes), 100);
    }

    ICCProfileData icc;
    bool ok = ReadICCProfile(tmp.path, icc);

    CHECK_FALSE(ok);
}

// ============================================================================
// 1D Cube Loading
// ============================================================================

// ============================================================================
// TRC-based LUT Generation
// ============================================================================

TEST_CASE("FromTRC SDR: gamma 2.2 TRC produces identity LUT") {
    // Build 256-entry TRC matching the target: trc[i] = pow(i/255, 2.2)
    // Display already has 2.2 gamma — no correction needed
    std::vector<float> trc(256);
    for (int i = 0; i < 256; i++) trc[i] = powf((float)i / 255.0f, 2.2f);

    std::vector<float> lut(64);
    GenerateMHC2LUT_FromTRC_SDR(trc, lut.data(), 64);

    CHECK(lut[0] == doctest::Approx(0.0f).epsilon(0.01));
    CHECK(lut[63] == doctest::Approx(1.0f).epsilon(0.01));
    // Midpoint should be near identity (display matches target)
    CHECK(lut[32] == doctest::Approx(32.0f / 63.0f).epsilon(0.02));
}

TEST_CASE("FromTRC SDR: linear TRC produces non-identity LUT") {
    // Linear TRC: display is "too bright" — no gamma curve
    std::vector<float> trc(256);
    for (int i = 0; i < 256; i++) trc[i] = (float)i / 255.0f;

    std::vector<float> lut(64);
    GenerateMHC2LUT_FromTRC_SDR(trc, lut.data(), 64);

    // Should differ from identity (compensating for missing gamma)
    bool differs = false;
    for (int i = 5; i < 60; i++) {
        float identity = (float)i / 63.0f;
        if (std::fabs(lut[i] - identity) > 0.01f) { differs = true; break; }
    }
    CHECK(differs);

    // Verify monotonicity
    for (int i = 1; i < 64; i++) {
        CHECK(lut[i] >= lut[i - 1]);
    }
}

TEST_CASE("FromTRC SDR: targetGamma 2.4 differs from 2.2") {
    // BT.1886 uses 2.4 gamma; the LUT should differ from the default 2.2 path
    std::vector<float> trc(256);
    for (int i = 0; i < 256; i++) trc[i] = powf((float)i / 255.0f, 2.2f);

    std::vector<float> lut22(64), lut24(64);
    GenerateMHC2LUT_FromTRC_SDR(trc, lut22.data(), 64);           // default 2.2
    GenerateMHC2LUT_FromTRC_SDR(trc, lut24.data(), 64, 2.4f);     // BT.1886

    // Endpoints should be the same
    CHECK(lut24[0] == doctest::Approx(0.0f).epsilon(0.01));
    CHECK(lut24[63] == doctest::Approx(1.0f).epsilon(0.01));

    // Midtone values should differ (2.4 target is darker than 2.2)
    bool differs = false;
    for (int i = 10; i < 50; i++) {
        if (std::fabs(lut24[i] - lut22[i]) > 0.001f) { differs = true; break; }
    }
    CHECK(differs);

    // Monotonicity
    for (int i = 1; i < 64; i++) {
        CHECK(lut24[i] >= lut24[i - 1]);
    }
}

TEST_CASE("FromTRC SDR: gamma 2.4 TRC with targetGamma 2.4 is identity") {
    // Display already has 2.4 gamma and target is 2.4 → no correction needed
    std::vector<float> trc(256);
    for (int i = 0; i < 256; i++) trc[i] = powf((float)i / 255.0f, 2.4f);

    std::vector<float> lut(64);
    GenerateMHC2LUT_FromTRC_SDR(trc, lut.data(), 64, 2.4f);

    CHECK(lut[0] == doctest::Approx(0.0f).epsilon(0.01));
    CHECK(lut[63] == doctest::Approx(1.0f).epsilon(0.01));
    CHECK(lut[32] == doctest::Approx(32.0f / 63.0f).epsilon(0.02));
}

TEST_CASE("FromTRC HDR: PQ-shaped TRC produces identity LUT") {
    // A perfect PQ display: TRC(s) = PqEOTF(s) * 10000 / peakNits
    // For such a display, the MHC correction should be identity (no correction needed)
    float peakNits = 1000.0f;
    std::vector<float> trc(256);
    for (int i = 0; i < 256; i++) {
        float pqSignal = (float)i / 255.0f;
        trc[i] = std::min(PqEOTF(pqSignal) * 10000.0f / peakNits, 1.0f);
    }

    std::vector<float> lut(64);
    GenerateMHC2LUT_FromTRC_HDR(trc, lut.data(), 64, peakNits);

    CHECK(lut[0] == doctest::Approx(0.0f).epsilon(0.01));
    // At display peak PQ signal, output should be at peak
    float pqPeak = PqOETF(peakNits / 10000.0f);
    int peakIdx = (int)(pqPeak * 63.0f + 0.5f);
    CHECK(lut[peakIdx] == doctest::Approx(pqPeak).epsilon(0.03));
    // Midrange should be near-identity
    CHECK(lut[16] == doctest::Approx(16.0f / 63.0f).epsilon(0.03));
}

TEST_CASE("FromTRC HDR: linear TRC applies PQ pre-encoding") {
    // A linear display (TRC(s)=s) doesn't follow PQ — MHC must pre-encode
    float peakNits = 1000.0f;
    std::vector<float> trc(256);
    for (int i = 0; i < 256; i++) trc[i] = (float)i / 255.0f;

    std::vector<float> lut(64);
    GenerateMHC2LUT_FromTRC_HDR(trc, lut.data(), 64, peakNits);

    // For linear TRC, output should be PqEOTF(pqIn)*10000/peak (much darker than identity)
    // At pqIn=0.5 (index 32): PqEOTF(0.5)*10000/1000 ≈ 0.094 — far below 0.5
    CHECK(lut[32] < 0.15f);  // Much darker than identity
    CHECK(lut[0] == doctest::Approx(0.0f).epsilon(0.01));
}

// ============================================================================
// ExtractGrayscaleFromICC
// ============================================================================

TEST_CASE("ExtractGrayscaleFromICC: no TRC returns false") {
    ICCProfileData icc;
    icc.hasTRC = false;
    GrayscaleSettings gs;
    CHECK_FALSE(ExtractGrayscaleFromICC(icc, gs, false));
}

TEST_CASE("ExtractGrayscaleFromICC: too-short TRC returns false") {
    ICCProfileData icc;
    icc.hasTRC = true;
    icc.trcR = {0.5f};
    icc.trcG = {0.5f};
    icc.trcB = {0.5f};
    GrayscaleSettings gs;
    CHECK_FALSE(ExtractGrayscaleFromICC(icc, gs, false));
}

TEST_CASE("ExtractGrayscaleFromICC: identity TRC SDR") {
    ICCProfileData icc;
    icc.hasTRC = true;
    icc.trcR.resize(256);
    icc.trcG.resize(256);
    icc.trcB.resize(256);
    for (int i = 0; i < 256; i++) {
        float v = (float)i / 255.0f;
        icc.trcR[i] = v;
        icc.trcG[i] = v;
        icc.trcB[i] = v;
    }

    GrayscaleSettings gs;
    gs.pointCount = 20;
    bool ok = ExtractGrayscaleFromICC(icc, gs, false);
    CHECK(ok);
    CHECK(gs.enabled);
    REQUIRE(gs.points.size() == 20);
    // Identity TRC: endpoints should be 0 and 1
    CHECK(gs.points[0] == doctest::Approx(0.0f).epsilon(0.01));
    CHECK(gs.points[19] == doctest::Approx(1.0f).epsilon(0.01));
    // Midpoints should be reasonable (between 0 and 1, monotonic)
    for (int i = 1; i < 20; i++) {
        CHECK(gs.points[i] >= gs.points[i-1] - 0.001f);
    }

    // use24Gamma=true must NOT double-warp extracted points (GrayscaleSettings::points is always 2.2-domain;
    // downstream MHC/shader paths apply MhcGamma24Warp ahead of sampling points).
    GrayscaleSettings gs24;
    gs24.pointCount = 20;
    gs24.use24Gamma = true;
    REQUIRE(ExtractGrayscaleFromICC(icc, gs24, false));
    REQUIRE(gs24.points.size() == gs.points.size());
    for (size_t i = 0; i < gs.points.size(); ++i) {
        CHECK(gs24.points[i] == doctest::Approx(gs.points[i]).epsilon(1e-6));
    }
}

TEST_CASE("ExtractGrayscaleFromICC: HDR returns false (SDR TRC not applicable)") {
    // SDR ICC TRC describes the display's SDR-mode response (including calibration target),
    // not the display's HDR PQ tracking. Extraction correctly returns false for HDR.
    ICCProfileData icc;
    icc.hasTRC = true;
    icc.trcR.resize(256);
    icc.trcG.resize(256);
    icc.trcB.resize(256);
    for (int i = 0; i < 256; i++) {
        float v = (float)i / 255.0f;
        icc.trcR[i] = v;
        icc.trcG[i] = v;
        icc.trcB[i] = v;
    }

    GrayscaleSettings gs;
    gs.pointCount = 20;
    bool ok = ExtractGrayscaleFromICC(icc, gs, true);
    CHECK_FALSE(ok);
    CHECK_FALSE(gs.enabled);
}

// ============================================================================
// ExtractGrayscaleFromCube
// ============================================================================

TEST_CASE("ExtractGrayscaleFromCube: invalid path returns false") {
    GrayscaleSettings gs;
    CHECK_FALSE(ExtractGrayscaleFromCube(L"nonexistent_file.cube", gs));
}

TEST_CASE("ExtractGrayscaleFromCube: identity cube extracts near-identity") {
    GrayscaleSettings gs;
    gs.pointCount = 20;
    REQUIRE_MESSAGE(ExtractGrayscaleFromCube(FindRepoFileMhc(L"tests\\fixtures\\identity_17.cube"), gs),
                    "identity_17.cube fixture missing or unreadable");
    CHECK(gs.enabled);
    REQUIRE(gs.points.size() == 20);
    // Identity cube: neutral axis R=G=B should produce near-identity grayscale
    CHECK(gs.points[0] == doctest::Approx(0.0f).epsilon(0.05));
    CHECK(gs.points[19] == doctest::Approx(1.0f).epsilon(0.05));
}

// ============================================================================
// WriteMHC2Profile
// ============================================================================

TEST_CASE("WriteMHC2Profile: write and read back") {
    MHC2ProfileParams params;
    params.monitorName = L"TestMonitor";
    params.displayPrimaries = kSRGB;
    params.primariesEnabled = false;
    params.grayscaleEnabled = false;
    params.isHDR = false;

    std::vector<uint8_t> data;
    REQUIRE(GenerateMHC2Profile(params, data));

    TempFile tmp(L"_test_write_profile.icm");
    REQUIRE(WriteMHC2Profile(data, tmp.path));

    // Read back and verify byte-for-byte match
    std::ifstream f(tmp.path, std::ios::binary | std::ios::ate);
    REQUIRE(f.good());
    auto fileSize = f.tellg();
    CHECK(fileSize == (std::streamoff)data.size());

    f.seekg(0);
    std::vector<uint8_t> readBack(fileSize);
    f.read(reinterpret_cast<char*>(readBack.data()), fileSize);
    CHECK(readBack == data);
}

TEST_CASE("WriteMHC2Profile: invalid path returns false") {
    std::vector<uint8_t> data = {0x01, 0x02, 0x03};
    CHECK_FALSE(WriteMHC2Profile(data, L"Z:\\nonexistent\\dir\\file.icm"));
}

// ============================================================================
// SDR LUT: Non-trivial Grayscale
// ============================================================================

TEST_CASE("SDR LUT: non-trivial grayscale correction") {
    GrayscaleData gs = {};
    gs.enabled = true;
    gs.pointCount = 20;
    gs.initLinear();
    // Modify midtone point to be darker
    gs.points[10] = gs.points[10] * 0.8f;

    std::vector<float> lut(1024);
    GenerateMHC2LUT_SDR(gs, lut.data(), 1024);

    // Endpoints preserved
    CHECK(lut[0] == doctest::Approx(0.0f).epsilon(0.001));
    CHECK(lut[1023] == doctest::Approx(1.0f).epsilon(0.001));

    // Should differ from identity at midtones
    std::vector<float> identityLut(1024);
    GrayscaleData gsId = {};
    gsId.enabled = false;
    gsId.pointCount = 20;
    gsId.initLinear();
    GenerateMHC2LUT_SDR(gsId, identityLut.data(), 1024);

    bool differs = false;
    for (int i = 200; i < 800; i++) {
        if (std::fabs(lut[i] - identityLut[i]) > 0.001f) { differs = true; break; }
    }
    CHECK(differs);
}

// ============================================================================
// HDR LUT: Monotonicity
// ============================================================================

TEST_CASE("HDR LUT: monotonicity") {
    GrayscaleData gs = {};
    gs.enabled = true;
    gs.pointCount = 20;
    gs.initLinearPQ();

    std::vector<float> lut(4096);
    GenerateMHC2LUT_HDR(gs, 1000.0f, lut.data(), 4096);

    for (int i = 1; i < 4096; i++) {
        CHECK(lut[i] >= lut[i - 1]);
    }
}

// ============================================================================
// 1D Cube Loading
// ============================================================================

// ============================================================================
// HDR TRC LUT Pipeline (pqIn → PqEOTF → InvertTRC → pqOut)
// ============================================================================

TEST_CASE("FromTRC HDR: raised black floor maps to non-zero output") {
    // Display with 5% black floor: trc[0] = 0.05 (non-zero minimum luminance)
    // Without BPC, PQ 0% targets linear 0.0 → InvertTRC finds signal near 0
    // (below the display's floor), so shadow detail is lost
    float peakNits = 1000.0f;
    int N = 256;
    std::vector<float> trc(N);
    float blackFloor = 0.05f;
    for (int i = 0; i < N; i++) {
        float t = (float)i / (float)(N - 1);
        trc[i] = std::min(PqEOTF(t) * 10000.0f / peakNits, 1.0f);
        // Shift up by black floor
        trc[i] = blackFloor + trc[i] * (1.0f - blackFloor);
    }

    std::vector<float> lut(64);
    GenerateMHC2LUT_FromTRC_HDR(trc, lut.data(), 64, peakNits);

    // At pqIn=0: target=0.0, InvertTRC(trc, 0.0) → signal ≈ 0 (below trc[0]=0.05)
    CHECK(lut[0] >= 0.0f);
    CHECK(lut[0] < 0.02f);  // Very low signal — below the display's floor

    // Monotonicity preserved
    for (int i = 1; i < 64; i++) {
        CHECK(lut[i] >= lut[i - 1]);
    }

    // Peak maps to 1.0
    CHECK(lut[63] == doctest::Approx(1.0f).epsilon(0.02));
}

TEST_CASE("FromTRC HDR: perfect PQ display produces near-identity") {
    // TRC perfectly matches PQ → InvertTRC(target) ≈ pqIn (identity)
    float peakNits = 1000.0f;
    int N = 256;
    std::vector<float> trc(N);
    for (int i = 0; i < N; i++) {
        float pq = (float)i / (float)(N - 1);
        trc[i] = std::min(PqEOTF(pq) * 10000.0f / peakNits, 1.0f);
    }
    CHECK(trc[0] == doctest::Approx(0.0f).epsilon(1e-6));

    std::vector<float> lut(64);
    GenerateMHC2LUT_FromTRC_HDR(trc, lut.data(), 64, peakNits);

    // Near-identity: pqOut ≈ pqIn at sampled points
    CHECK(lut[0] == doctest::Approx(0.0f).epsilon(0.01));
    CHECK(lut[16] == doctest::Approx(16.0f / 63.0f).epsilon(0.03));
    CHECK(lut[32] == doctest::Approx(32.0f / 63.0f).epsilon(0.03));
}

TEST_CASE("FromTRC HDR: endpoints and monotonicity at various peaks") {
    // Pipeline: pqIn → PqEOTF(pqIn)*10000/peak → clamp to 1.0 → InvertTRC → pqOut
    // At pqIn=0: targetLinear=0 → InvertTRC(0.0) ≈ 0.0
    // At peak: targetLinear=1.0 → InvertTRC(1.0) ≈ 1.0
    float peaks[] = { 400.0f, 1000.0f, 4000.0f };
    for (float peakNits : peaks) {
        int N = 256;
        std::vector<float> trc(N);
        for (int i = 0; i < N; i++) {
            trc[i] = (float)i / (float)(N - 1);  // Linear ramp
        }

        std::vector<float> lut(64);
        GenerateMHC2LUT_FromTRC_HDR(trc, lut.data(), 64, peakNits);

        CHECK(lut[0] == doctest::Approx(0.0f).epsilon(0.02));
        CHECK(lut[63] == doctest::Approx(1.0f).epsilon(0.02));

        // Monotonicity
        for (int i = 1; i < 64; i++) {
            CHECK(lut[i] >= lut[i - 1]);
        }
    }
}

// ============================================================================
// HDR Per-Channel TRC Profile Generation
// ============================================================================

TEST_CASE("GenerateMHC2Profile: per-channel HDR TRC generates valid profile") {
    MHC2ProfileParams params;
    params.monitorName = L"TestHDR_TRC";
    params.displayPrimaries = kBT2020;
    params.primariesEnabled = true;
    params.isHDR = true;
    params.peakNits = 1000.0f;
    params.hasPerChannelTRC = true;

    // Create slightly different TRC per channel (simulating per-channel PQ tracking errors)
    int N = 256;
    params.trcR.resize(N);
    params.trcG.resize(N);
    params.trcB.resize(N);
    for (int i = 0; i < N; i++) {
        float pq = (float)i / (float)(N - 1);
        float base = std::min(PqEOTF(pq) * 10000.0f / 1000.0f, 1.0f);
        params.trcR[i] = base * 0.98f;  // Red slightly dim
        params.trcG[i] = base;           // Green perfect
        params.trcB[i] = base * 0.95f;  // Blue more dim
    }
    params.grayscaleEnabled = true;
    params.grayscale.enabled = true;

    std::vector<uint8_t> data;
    REQUIRE(GenerateMHC2Profile(params, data));
    CHECK(data.size() > 132);

    // Write and read back to verify validity
    TempFile tmp(L"_test_hdr_trc_profile.icm");
    {
        std::ofstream f(tmp.path, std::ios::binary);
        f.write(reinterpret_cast<const char*>(data.data()), data.size());
    }
    ICCProfileData icc;
    REQUIRE(ReadICCProfile(tmp.path, icc));
    CHECK(icc.hasTRC);
}

TEST_CASE("GenerateMHC2Profile: per-channel TRC takes precedence over grayscale") {
    // When both hasPerChannelTRC and grayscaleEnabled are set,
    // the per-channel TRC path should execute (params.hasPrecomputedCorrection check first,
    // then hasPerChannelTRC, then grayscale fallback)
    MHC2ProfileParams paramsWithTRC;
    paramsWithTRC.monitorName = L"TestTRC";
    paramsWithTRC.displayPrimaries = kBT2020;
    paramsWithTRC.primariesEnabled = false;
    paramsWithTRC.isHDR = true;
    paramsWithTRC.peakNits = 1000.0f;
    paramsWithTRC.hasPerChannelTRC = true;
    // Linear TRC (very different from PQ — will produce non-identity LUT)
    paramsWithTRC.trcR.resize(256);
    paramsWithTRC.trcG.resize(256);
    paramsWithTRC.trcB.resize(256);
    for (int i = 0; i < 256; i++) {
        float v = (float)i / 255.0f;
        paramsWithTRC.trcR[i] = v;
        paramsWithTRC.trcG[i] = v;
        paramsWithTRC.trcB[i] = v;
    }
    paramsWithTRC.grayscaleEnabled = true;
    paramsWithTRC.grayscale.enabled = true;
    paramsWithTRC.grayscale.pointCount = 20;
    paramsWithTRC.grayscale.initLinearPQ();

    MHC2ProfileParams paramsGSOnly;
    paramsGSOnly.monitorName = L"TestGS";
    paramsGSOnly.displayPrimaries = kBT2020;
    paramsGSOnly.primariesEnabled = false;
    paramsGSOnly.isHDR = true;
    paramsGSOnly.peakNits = 1000.0f;
    paramsGSOnly.hasPerChannelTRC = false;
    paramsGSOnly.grayscaleEnabled = true;
    paramsGSOnly.grayscale.enabled = true;
    paramsGSOnly.grayscale.pointCount = 20;
    paramsGSOnly.grayscale.initLinearPQ();

    std::vector<uint8_t> dataTRC, dataGS;
    REQUIRE(GenerateMHC2Profile(paramsWithTRC, dataTRC));
    REQUIRE(GenerateMHC2Profile(paramsGSOnly, dataGS));

    // The profiles should differ in their LUT data (TRC path vs grayscale path)
    CHECK(dataTRC != dataGS);
}

// ============================================================================
// TRC Normalization & isLUTBased Detection
// ============================================================================

// Helper: build a minimal synthetic ICC file for testing ReadICCProfile behavior.
// Creates a valid ICC with rTRC/gTRC/bTRC curv tags (tabular) and optional A2B0 tag.
static std::vector<uint8_t> BuildSyntheticICC(
    const std::vector<uint16_t>& trcR,
    const std::vector<uint16_t>& trcG,
    const std::vector<uint16_t>& trcB,
    bool includeA2B0 = false)
{
    // Each curv tag: 4 (type) + 4 (reserved) + 4 (count) + count*2 (data)
    auto curvSize = [](size_t count) -> uint32_t { return 12 + (uint32_t)count * 2; };
    uint32_t rSize = curvSize(trcR.size());
    uint32_t gSize = curvSize(trcG.size());
    uint32_t bSize = curvSize(trcB.size());

    uint32_t tagCount = 3 + (includeA2B0 ? 1 : 0);
    uint32_t tagTableSize = 4 + tagCount * 12;
    uint32_t dataStart = 128 + tagTableSize;

    // Pad each tag to 4-byte boundary
    auto pad4 = [](uint32_t v) -> uint32_t { return (v + 3) & ~3u; };
    uint32_t rOff = dataStart;
    uint32_t gOff = rOff + pad4(rSize);
    uint32_t bOff = gOff + pad4(gSize);
    uint32_t a2b0Off = bOff + pad4(bSize);
    uint32_t a2b0Size = 16;  // Minimal dummy tag
    uint32_t profileSize = includeA2B0 ? (a2b0Off + pad4(a2b0Size)) : (bOff + pad4(bSize));

    std::vector<uint8_t> data(profileSize, 0);
    auto writeBE32 = [&](size_t off, uint32_t v) {
        data[off] = (uint8_t)(v >> 24); data[off+1] = (uint8_t)(v >> 16);
        data[off+2] = (uint8_t)(v >> 8); data[off+3] = (uint8_t)v;
    };
    auto writeBE16 = [&](size_t off, uint16_t v) {
        data[off] = (uint8_t)(v >> 8); data[off+1] = (uint8_t)v;
    };
    auto writeSig = [&](size_t off, const char* s) {
        data[off] = s[0]; data[off+1] = s[1]; data[off+2] = s[2]; data[off+3] = s[3];
    };

    // Header
    writeBE32(0, profileSize);      // Profile size
    writeSig(36, "acsp");           // ICC signature

    // Tag table
    writeBE32(128, tagCount);
    size_t t = 132;
    writeSig(t, "rTRC"); writeBE32(t+4, rOff); writeBE32(t+8, rSize); t += 12;
    writeSig(t, "gTRC"); writeBE32(t+4, gOff); writeBE32(t+8, gSize); t += 12;
    writeSig(t, "bTRC"); writeBE32(t+4, bOff); writeBE32(t+8, bSize); t += 12;
    if (includeA2B0) {
        writeSig(t, "A2B0"); writeBE32(t+4, a2b0Off); writeBE32(t+8, a2b0Size); t += 12;
    }

    // Write curv tags
    auto writeCurv = [&](uint32_t off, const std::vector<uint16_t>& vals) {
        writeSig(off, "curv");                    // Type signature
        writeBE32(off + 4, 0);                    // Reserved
        writeBE32(off + 8, (uint32_t)vals.size()); // Count
        for (size_t i = 0; i < vals.size(); i++) {
            writeBE16(off + 12 + i * 2, vals[i]);
        }
    };
    writeCurv(rOff, trcR);
    writeCurv(gOff, trcG);
    writeCurv(bOff, trcB);

    return data;
}

TEST_CASE("ICC: TRC normalization scales channels to reach 1.0") {
    // Build synthetic ICC with TRC maxes: R=0.90, G=0.85, B=0.72
    int N = 64;
    std::vector<uint16_t> r(N), g(N), b(N);
    for (int i = 0; i < N; i++) {
        float t = (float)i / (float)(N - 1);
        r[i] = (uint16_t)(t * 0.90f * 65535.0f + 0.5f);
        g[i] = (uint16_t)(t * 0.85f * 65535.0f + 0.5f);
        b[i] = (uint16_t)(t * 0.72f * 65535.0f + 0.5f);
    }

    auto data = BuildSyntheticICC(r, g, b);
    TempFile tmp(L"_test_trc_norm.icm");
    { std::ofstream f(tmp.path, std::ios::binary); f.write((const char*)data.data(), data.size()); }

    ICCProfileData icc;
    REQUIRE(ReadICCProfile(tmp.path, icc));
    CHECK(icc.hasTRC);

    // After normalization, all channels should reach 1.0
    CHECK(icc.trcR.back() == doctest::Approx(1.0f).epsilon(0.01));
    CHECK(icc.trcG.back() == doctest::Approx(1.0f).epsilon(0.01));
    CHECK(icc.trcB.back() == doctest::Approx(1.0f).epsilon(0.01));

    // Shape preserved: midpoint ratios should be maintained
    // Original mid R = 0.45/0.90 = 0.50, normalized should still be ~0.50
    int mid = N / 2;
    CHECK(icc.trcR[mid] == doctest::Approx(0.50f).epsilon(0.02));
    CHECK(icc.trcG[mid] == doctest::Approx(0.50f).epsilon(0.02));
    CHECK(icc.trcB[mid] == doctest::Approx(0.50f).epsilon(0.02));
}

TEST_CASE("ICC: isLUTBased false for standard matrix+TRC profile") {
    // Build synthetic ICC without A2B0/B2A0 tags
    int N = 32;
    std::vector<uint16_t> trc(N);
    for (int i = 0; i < N; i++) trc[i] = (uint16_t)((float)i / (float)(N - 1) * 65535.0f);

    auto data = BuildSyntheticICC(trc, trc, trc, false);
    TempFile tmp(L"_test_not_lut_based.icm");
    { std::ofstream f(tmp.path, std::ios::binary); f.write((const char*)data.data(), data.size()); }

    ICCProfileData icc;
    REQUIRE(ReadICCProfile(tmp.path, icc));
    CHECK_FALSE(icc.isLUTBased);
}

TEST_CASE("ICC: isLUTBased true when A2B0 tag present") {
    // Build synthetic ICC with A2B0 tag
    int N = 32;
    std::vector<uint16_t> trc(N);
    for (int i = 0; i < N; i++) trc[i] = (uint16_t)((float)i / (float)(N - 1) * 65535.0f);

    auto data = BuildSyntheticICC(trc, trc, trc, true);
    TempFile tmp(L"_test_lut_based.icm");
    { std::ofstream f(tmp.path, std::ios::binary); f.write((const char*)data.data(), data.size()); }

    ICCProfileData icc;
    REQUIRE(ReadICCProfile(tmp.path, icc));
    CHECK(icc.isLUTBased);
    // TRC should still be read (isLUTBased is just a flag, not a filter)
    CHECK(icc.hasTRC);
}

// ============================================================================
// 1D Cube Loading
// ============================================================================

TEST_CASE("1D cube: valid identity file") {
    std::vector<float> r, g, b;
    REQUIRE_MESSAGE(Load1DCubeLUT(FindRepoFileMhc(L"tests\\fixtures\\test_1d.cube"), r, g, b),
                    "test_1d.cube fixture missing or unreadable");
    CHECK(r.size() == 16);
    CHECK(g.size() == 16);
    CHECK(b.size() == 16);

    // Should be identity ramp
    CHECK(r[0] == doctest::Approx(0.0f).epsilon(0.001));
    CHECK(r[15] == doctest::Approx(1.0f).epsilon(0.001));
}

// ============================================================================
// Per-channel grayscale evaluation
// ============================================================================

TEST_CASE("Grayscale SDR per-channel: R=G=B equals single-value") {
    GrayscaleData gs;
    gs.enabled = true;
    gs.pointCount = 20;
    gs.initLinear();  // Also initializes pointsR/G/B to match points
    // Modify some points
    for (int i = 0; i < 20; i++) {
        float t = (float)i / 19.0f;
        gs.points[i] = t * t * 0.9f + 0.05f * t;  // Non-trivial curve
        gs.pointsR[i] = gs.points[i];
        gs.pointsG[i] = gs.points[i];
        gs.pointsB[i] = gs.points[i];
    }

    // When per-channel matches single-value, results must be identical
    float testInputs[] = { 0.0f, 0.01f, 0.1f, 0.25f, 0.5f, 0.75f, 1.0f };
    for (float Y : testInputs) {
        float single = EvalGrayscaleSDR(Y, gs);
        float chR = EvalGrayscaleSDR_Channel(Y, gs, 0);
        float chG = EvalGrayscaleSDR_Channel(Y, gs, 1);
        float chB = EvalGrayscaleSDR_Channel(Y, gs, 2);
        CHECK(chR == doctest::Approx(single).epsilon(0.0001));
        CHECK(chG == doctest::Approx(single).epsilon(0.0001));
        CHECK(chB == doctest::Approx(single).epsilon(0.0001));
    }
}

TEST_CASE("Grayscale SDR per-channel: independent corrections") {
    GrayscaleData gs;
    gs.enabled = true;
    gs.pointCount = 10;
    gs.initLinear();
    // Set different R/G/B at midpoint (index 5)
    // Base points are all equal, but per-channel differs
    float t5 = 5.0f / 9.0f;
    float base = t5 * t5;
    gs.pointsR[5] = base * 0.9f;  // R darker
    gs.pointsG[5] = base * 1.0f;  // G unchanged
    gs.pointsB[5] = base * 1.1f;  // B brighter

    float Y = base;  // Linear value at index 5
    float chR = EvalGrayscaleSDR_Channel(Y, gs, 0);
    float chG = EvalGrayscaleSDR_Channel(Y, gs, 1);
    float chB = EvalGrayscaleSDR_Channel(Y, gs, 2);
    CHECK(chR < chG);
    CHECK(chG < chB);
}

TEST_CASE("Grayscale HDR per-channel: R=G=B equals single-value") {
    GrayscaleData gs;
    gs.enabled = true;
    gs.pointCount = 20;
    gs.peakNits = 1000.0f;
    gs.initLinearPQ();
    // Modify to non-trivial curve
    for (int i = 0; i < 20; i++) {
        float t = (float)i / 19.0f;
        gs.points[i] = t * 0.95f + 0.025f * t * t;
        gs.pointsR[i] = gs.points[i];
        gs.pointsG[i] = gs.points[i];
        gs.pointsB[i] = gs.points[i];
    }

    float pqPeak = PqOETF(1000.0f / 10000.0f);
    float testPQ[] = { 0.0f, 0.1f, 0.3f, 0.5f, 0.7f, pqPeak };
    for (float pq : testPQ) {
        float single = EvalGrayscaleHDR(pq, gs, pqPeak);
        float chR = EvalGrayscaleHDR_Channel(pq, gs, pqPeak, 0);
        float chG = EvalGrayscaleHDR_Channel(pq, gs, pqPeak, 1);
        float chB = EvalGrayscaleHDR_Channel(pq, gs, pqPeak, 2);
        CHECK(chR == doctest::Approx(single).epsilon(0.0001));
        CHECK(chG == doctest::Approx(single).epsilon(0.0001));
        CHECK(chB == doctest::Approx(single).epsilon(0.0001));
    }
}

TEST_CASE("Grayscale HDR per-channel: independent corrections") {
    GrayscaleData gs;
    gs.enabled = true;
    gs.pointCount = 10;
    gs.peakNits = 1000.0f;
    gs.initLinearPQ();
    // Make R < G < B at midpoint
    gs.pointsR[5] = gs.points[5] * 0.95f;
    gs.pointsG[5] = gs.points[5] * 1.00f;
    gs.pointsB[5] = gs.points[5] * 1.05f;

    float pqPeak = PqOETF(1000.0f / 10000.0f);
    float pqMid = (5.0f / 9.0f) * pqPeak;
    float chR = EvalGrayscaleHDR_Channel(pqMid, gs, pqPeak, 0);
    float chG = EvalGrayscaleHDR_Channel(pqMid, gs, pqPeak, 1);
    float chB = EvalGrayscaleHDR_Channel(pqMid, gs, pqPeak, 2);
    CHECK(chR < chG);
    CHECK(chG < chB);
}

TEST_CASE("Grayscale HDR per-channel: above-peak extrapolation") {
    GrayscaleData gs;
    gs.enabled = true;
    gs.pointCount = 20;
    gs.peakNits = 1000.0f;
    gs.initLinearPQ();
    // Set per-channel corrections
    for (int i = 0; i < 20; i++) {
        gs.pointsR[i] = gs.points[i] * 0.95f;
        gs.pointsG[i] = gs.points[i] * 1.00f;
        gs.pointsB[i] = gs.points[i] * 1.05f;
    }

    float pqPeak = PqOETF(1000.0f / 10000.0f);
    float abovePeak = pqPeak + 0.1f;
    for (int ch = 0; ch < 3; ch++) {
        float result = EvalGrayscaleHDR_Channel(abovePeak, gs, pqPeak, ch);
        CHECK(std::isfinite(result));
        CHECK(result > 0.0f);
    }
    // Ordering should be preserved above peak (R < G < B corrections)
    float rAbove = EvalGrayscaleHDR_Channel(abovePeak, gs, pqPeak, 0);
    float gAbove = EvalGrayscaleHDR_Channel(abovePeak, gs, pqPeak, 1);
    float bAbove = EvalGrayscaleHDR_Channel(abovePeak, gs, pqPeak, 2);
    CHECK(rAbove <= gAbove);
    CHECK(gAbove <= bAbove);
}

TEST_CASE("MHC LUT SDR per-channel: R/G/B differ") {
    GrayscaleData gs;
    gs.enabled = true;
    gs.pointCount = 10;
    gs.initLinear();
    // Make R slightly darker, B slightly brighter than G
    for (int i = 0; i < 10; i++) {
        gs.pointsR[i] = gs.points[i] * 0.95f;
        gs.pointsG[i] = gs.points[i];
        gs.pointsB[i] = gs.points[i] * 1.05f;
    }

    const int lutSize = 256;
    std::vector<float> lutR(lutSize), lutG(lutSize), lutB(lutSize);
    GenerateMHC2LUT_SDR_Channel(gs, lutR.data(), lutSize, 0);
    GenerateMHC2LUT_SDR_Channel(gs, lutG.data(), lutSize, 1);
    GenerateMHC2LUT_SDR_Channel(gs, lutB.data(), lutSize, 2);

    // Endpoints preserved
    CHECK(lutR[0] == doctest::Approx(0.0f).epsilon(0.001));
    CHECK(lutG[0] == doctest::Approx(0.0f).epsilon(0.001));
    CHECK(lutB[0] == doctest::Approx(0.0f).epsilon(0.001));

    // Mid-LUT values should differ: R < G < B
    CHECK(lutR[128] < lutG[128]);
    CHECK(lutG[128] < lutB[128]);
}

// ============================================================================
// Scanout base (the live edit preview's matrix + base LUTs; mhc_preview.h, test_mhc_preview.cpp)
// ============================================================================

TEST_CASE("MHC scanout base: the bake's building blocks") {
    // The preview reproduces the profile from these (with the correction composed per edit). Lock them to the
    // matrix + base LUT the bake's own building blocks (ComputeMHC2Matrix / GenerateMHC2LUT_SDR_Channel) produce.
    auto ComputeSdrScanoutForShader = [](const MHC2ProfileParams& p, float r9[9], std::vector<float>& bR,
                                         std::vector<float>& bG, std::vector<float>& bB) {
        MhcScanout s;
        if (!ComputeMhcScanoutBase(p, s)) return false;
        for (int i = 0; i < 9; i++) r9[i] = s.applied[i];
        bR = s.lut[0]; bG = s.lut[1]; bB = s.lut[2];
        return true;
    };

    // (1) primaries OFF + no base GS => identity matrix + identity base LUT.
    {
        MHC2ProfileParams p; p.isHDR = false;
        float r9[9]; std::vector<float> bR, bG, bB;
        REQUIRE(ComputeSdrScanoutForShader(p, r9, bR, bG, bB));
        CHECK(r9[0] == doctest::Approx(1.0f).epsilon(1e-4));
        CHECK(r9[1] == doctest::Approx(0.0f).epsilon(1e-4));
        CHECK(r9[4] == doctest::Approx(1.0f).epsilon(1e-4));
        CHECK(r9[8] == doctest::Approx(1.0f).epsilon(1e-4));
        REQUIRE(bR.size() == 1024u);
        for (int j : {0, 256, 512, 1023}) {
            float expect = (float)j / 1023.0f;
            CHECK(bR[j] == doctest::Approx(expect).epsilon(0.01));
            CHECK(bG[j] == doctest::Approx(expect).epsilon(0.01));
            CHECK(bB[j] == doctest::Approx(expect).epsilon(0.01));
        }
    }

    // (2) primaries ON (sRGB->P3) => as-applied matrix matches ComputeMHC2Matrix's result.
    {
        MHC2ProfileParams p; p.isHDR = false; p.primariesEnabled = true; p.displayPrimaries = kP3D65;
        float r9[9]; std::vector<float> bR, bG, bB;
        REQUIRE(ComputeSdrScanoutForShader(p, r9, bR, bG, bB));
        float mhc[12], expect9[9];
        ComputeMHC2Matrix(kSRGB, kP3D65, false, mhc, nullptr, expect9);
        for (int i = 0; i < 9; i++) CHECK(r9[i] == doctest::Approx(expect9[i]).epsilon(1e-4));
    }

    // (3) base GS on => base LUT matches GenerateMHC2LUT_SDR_Channel.
    {
        MHC2ProfileParams p; p.isHDR = false;
        p.grayscaleEnabled = true; p.grayscale.enabled = true; p.grayscale.pointCount = 32;
        for (int i = 0; i < 32; i++) {
            float sig = (float)i / 31.0f; sig = sig * sig;
            p.grayscale.points[i]  = sig;
            p.grayscale.pointsR[i] = sig * 0.97f;
            p.grayscale.pointsG[i] = sig;
            p.grayscale.pointsB[i] = sig * 1.03f;
        }
        float r9[9]; std::vector<float> bR, bG, bB;
        REQUIRE(ComputeSdrScanoutForShader(p, r9, bR, bG, bB));
        std::vector<float> refR(1024);
        GenerateMHC2LUT_SDR_Channel(p.grayscale, refR.data(), 1024, 0);
        for (int j : {0, 200, 512, 800, 1023})
            CHECK(bR[j] == doctest::Approx(refR[j]).epsilon(1e-4));
    }
}

TEST_CASE("SDR full-preview: per-channel correction model (not luma-ratio)") {
    // The shader's full-preview composes the correction PER-CHANNEL (EvalGrayscaleSDR_Channel),
    // exactly like the bake — NOT the luma-ratio ApplyGrayscaleCorrection (which only matches for
    // gray). A red-only slam at a dark red over a bright green/blue must be caught by the
    // per-channel model and MISSED by the luma model — proving why the per-channel form is needed.
    GrayscaleData corr; corr.enabled = true; corr.pointCount = 32;
    for (int i = 0; i < 32; i++) {
        float sig = (float)i / 31.0f; sig = sig * sig;
        corr.points[i] = sig; corr.pointsR[i] = sig; corr.pointsG[i] = sig; corr.pointsB[i] = sig;
    }
    corr.pointsR[8] = std::clamp(corr.pointsR[8] * 1.5f, 0.0f, 1.0f);  // red-only slam at slot 8

    // Post-base per-channel signals: dark red (~slot 8), bright green/blue (~slot 20+).
    float vR = 0.07f, vG = 0.5f, vB = 0.5f;

    // Per-channel direct model (bake == shader full-preview).
    float bakeR = EvalGrayscaleSDR_Channel(vR, corr, 0);
    float bakeG = EvalGrayscaleSDR_Channel(vG, corr, 1);
    float bakeB = EvalGrayscaleSDR_Channel(vB, corr, 2);

    // Old luma-ratio model (ApplyGrayscaleCorrection): single luma index + ratio scaling.
    float Y = 0.2126f * vR + 0.7152f * vG + 0.0722f * vB;
    float idx = std::sqrt(std::clamp(Y, 0.0f, 1.0f)) * 31.0f;
    int i0 = (int)std::floor(idx), i1 = std::min(i0 + 1, 31); float t = idx - std::floor(idx);
    float s0 = std::sqrt(std::max(corr.pointsR[i0], 0.0f)), s1 = std::sqrt(std::max(corr.pointsR[i1], 0.0f));
    float cR = s0 + (s1 - s0) * t; cR *= cR;
    float lumaR = vR * cR / Y;

    // Per-channel R sees the slot-8 slam (its own index ~8); luma indexes by Y (~slot 20) and misses it.
    CHECK(bakeR > vR * 1.2f);                       // per-channel catches the slam
    CHECK(lumaR == doctest::Approx(vR).epsilon(0.05));  // luma model misses it
    CHECK(std::fabs(bakeR - lumaR) > 0.005f);       // the two models genuinely diverge
    // Green/blue identity curves are unaffected by the red slam.
    CHECK(bakeG == doctest::Approx(vG).epsilon(0.02));
    CHECK(bakeB == doctest::Approx(vB).epsilon(0.02));
}

TEST_CASE("MHC LUT HDR per-channel: R/G/B differ") {
    GrayscaleData gs;
    gs.enabled = true;
    gs.pointCount = 10;
    gs.peakNits = 1000.0f;
    gs.initLinearPQ();
    for (int i = 0; i < 10; i++) {
        gs.pointsR[i] = gs.points[i] * 0.95f;
        gs.pointsG[i] = gs.points[i];
        gs.pointsB[i] = gs.points[i] * 1.05f;
    }

    const int lutSize = 512;
    std::vector<float> lutR(lutSize), lutG(lutSize), lutB(lutSize);
    GenerateMHC2LUT_HDR_Channel(gs, 1000.0f, lutR.data(), lutSize, 0);
    GenerateMHC2LUT_HDR_Channel(gs, 1000.0f, lutG.data(), lutSize, 1);
    GenerateMHC2LUT_HDR_Channel(gs, 1000.0f, lutB.data(), lutSize, 2);

    // Endpoints
    CHECK(lutR[0] == doctest::Approx(0.0f).epsilon(0.001));
    CHECK(lutG[0] == doctest::Approx(0.0f).epsilon(0.001));
    CHECK(lutB[0] == doctest::Approx(0.0f).epsilon(0.001));

    // Mid-LUT: R < G < B
    CHECK(lutR[256] < lutG[256]);
    CHECK(lutG[256] < lutB[256]);
}

// ============================================================================
// 32-Point Grayscale Boundary Tests
// ============================================================================

TEST_CASE("Grayscale SDR: 32-point full sweep") {
    GrayscaleData gs;
    gs.enabled = true;
    gs.pointCount = 32;
    gs.initLinear();
    // Apply a sine-wave modulation to test interpolation across all 32 points
    for (int i = 0; i < 32; i++) {
        float t = (float)i / 31.0f;
        gs.points[i] = t * t + 0.02f * sinf(t * 6.28f);
        gs.points[i] = std::clamp(gs.points[i], 0.0f, 1.0f);
        gs.pointsR[i] = gs.points[i];
        gs.pointsG[i] = gs.points[i];
        gs.pointsB[i] = gs.points[i];
    }

    // Sweep through 100 input values — all must be finite and in range
    for (int i = 0; i <= 100; i++) {
        float Y = (float)i / 100.0f;
        float result = EvalGrayscaleSDR(Y, gs);
        CHECK(std::isfinite(result));
        CHECK(result >= 0.0f);
        CHECK(result <= 1.1f);
    }

    // Per-channel should match when R=G=B
    float Y = 0.5f;
    float single = EvalGrayscaleSDR(Y, gs);
    CHECK(EvalGrayscaleSDR_Channel(Y, gs, 0) == doctest::Approx(single).epsilon(0.0001));
    CHECK(EvalGrayscaleSDR_Channel(Y, gs, 1) == doctest::Approx(single).epsilon(0.0001));
    CHECK(EvalGrayscaleSDR_Channel(Y, gs, 2) == doctest::Approx(single).epsilon(0.0001));
}

TEST_CASE("Grayscale HDR: 32-point full sweep") {
    GrayscaleData gs;
    gs.enabled = true;
    gs.pointCount = 32;
    gs.peakNits = 1000.0f;
    gs.initLinearPQ();
    // Modulate some points
    for (int i = 0; i < 32; i++) {
        gs.points[i] *= (1.0f + 0.05f * sinf((float)i * 0.5f));
        gs.pointsR[i] = gs.points[i];
        gs.pointsG[i] = gs.points[i];
        gs.pointsB[i] = gs.points[i];
    }

    float pqPeak = PqOETF(1000.0f / 10000.0f);
    // Sweep PQ values 0 to pqPeak
    for (int i = 0; i <= 50; i++) {
        float pq = pqPeak * (float)i / 50.0f;
        float result = EvalGrayscaleHDR(pq, gs, pqPeak);
        CHECK(std::isfinite(result));
        CHECK(result >= 0.0f);
    }
}

// ============================================================================
// ICtCp Grayscale Offset Conversion
// ============================================================================

TEST_CASE("ICtCp offsets: identity produces zero deltas") {
    GrayscaleData gs;
    gs.enabled = true;
    gs.pointCount = 20;
    gs.peakNits = 1000.0f;
    gs.initLinearPQ();
    // Identity: all deviations = 1.0, so pointsR/G/B = points (equal per-channel)

    ComputeGrayscaleICtCpOffsets(gs);
    CHECK(gs.ictcpValid);

    // All deltas should be zero (or very close)
    for (int i = 0; i < 20; i++) {
        CHECK(gs.ictcpI[i] == doctest::Approx(0.0f).epsilon(0.001));
        CHECK(gs.ictcpCt[i] == doctest::Approx(0.0f).epsilon(0.001));
        CHECK(gs.ictcpCp[i] == doctest::Approx(0.0f).epsilon(0.001));
    }
}

TEST_CASE("ICtCp offsets: equal non-identity produces zero Ct/Cp") {
    GrayscaleData gs;
    gs.enabled = true;
    gs.pointCount = 20;
    gs.peakNits = 1000.0f;
    gs.initLinearPQ();
    // All channels equally brighter at midpoint
    for (int i = 0; i < 20; i++) {
        float boosted = gs.points[i] * 1.05f;
        gs.pointsR[i] = boosted;
        gs.pointsG[i] = boosted;
        gs.pointsB[i] = boosted;
    }

    ComputeGrayscaleICtCpOffsets(gs);
    CHECK(gs.ictcpValid);

    // Non-zero I deltas (luminance change), but Ct/Cp should be zero (no hue shift)
    for (int i = 1; i < 20; i++) {
        CHECK(gs.ictcpCt[i] == doctest::Approx(0.0f).epsilon(0.001));
        CHECK(gs.ictcpCp[i] == doctest::Approx(0.0f).epsilon(0.001));
    }
    // At least some mid-range points should have non-zero I delta
    bool anyNonZeroI = false;
    for (int i = 5; i < 15; i++) {
        if (std::fabs(gs.ictcpI[i]) > 1e-5f) anyNonZeroI = true;
    }
    CHECK(anyNonZeroI);
}

TEST_CASE("ICtCp offsets: red boost produces positive Cp") {
    GrayscaleData gs;
    gs.enabled = true;
    gs.pointCount = 20;
    gs.peakNits = 1000.0f;
    gs.initLinearPQ();
    // Boost red only at midpoints
    for (int i = 0; i < 20; i++) {
        gs.pointsR[i] = gs.points[i] * 1.10f;  // Red 10% brighter
        gs.pointsG[i] = gs.points[i];
        gs.pointsB[i] = gs.points[i];
    }

    ComputeGrayscaleICtCpOffsets(gs);
    CHECK(gs.ictcpValid);

    // Red boost should produce positive Cp (protan axis) at mid-range points
    // ICtCp Cp row: [4.378, -4.246, -0.133] — heavily weighted towards L (red-ish)
    // More L' (from red) → more positive Cp
    bool anyPositiveCp = false;
    for (int i = 5; i < 15; i++) {
        if (gs.ictcpCp[i] > 1e-5f) anyPositiveCp = true;
    }
    CHECK(anyPositiveCp);
}

TEST_CASE("ICtCp offsets: black point produces near-zero deltas") {
    GrayscaleData gs;
    gs.enabled = true;
    gs.pointCount = 20;
    gs.peakNits = 1000.0f;
    gs.initLinearPQ();
    // Modify only mid/high points, leave black (index 0) at identity
    for (int i = 5; i < 20; i++) {
        gs.pointsR[i] = gs.points[i] * 1.05f;
        gs.pointsG[i] = gs.points[i] * 0.95f;
        gs.pointsB[i] = gs.points[i];
    }

    ComputeGrayscaleICtCpOffsets(gs);

    // Index 0 (black) should have zero deltas regardless of other point modifications
    CHECK(gs.ictcpI[0] == doctest::Approx(0.0f).epsilon(0.001));
    CHECK(gs.ictcpCt[0] == doctest::Approx(0.0f).epsilon(0.001));
    CHECK(gs.ictcpCp[0] == doctest::Approx(0.0f).epsilon(0.001));
}

TEST_CASE("ICtCp offsets: peak value produces no NaN/infinity") {
    GrayscaleData gs;
    gs.enabled = true;
    gs.pointCount = 20;
    gs.peakNits = 1000.0f;
    gs.initLinearPQ();
    // Extreme corrections at peak
    gs.pointsR[19] = gs.points[19] * 1.25f;  // +25%
    gs.pointsG[19] = gs.points[19] * 0.75f;  // -25%
    gs.pointsB[19] = gs.points[19] * 1.25f;

    ComputeGrayscaleICtCpOffsets(gs);

    for (int i = 0; i < 20; i++) {
        CHECK(!std::isnan(gs.ictcpI[i]));
        CHECK(!std::isinf(gs.ictcpI[i]));
        CHECK(!std::isnan(gs.ictcpCt[i]));
        CHECK(!std::isinf(gs.ictcpCt[i]));
        CHECK(!std::isnan(gs.ictcpCp[i]));
        CHECK(!std::isinf(gs.ictcpCp[i]));
    }
    // Beyond pointCount should be zero (identity)
    for (int i = 20; i < 32; i++) {
        CHECK(gs.ictcpI[i] == doctest::Approx(0.0f).epsilon(0.001));
        CHECK(gs.ictcpCt[i] == doctest::Approx(0.0f).epsilon(0.001));
        CHECK(gs.ictcpCp[i] == doctest::Approx(0.0f).epsilon(0.001));
    }
}

// ============================================================================
// SECTION: White Balance Matrix Baking
// ============================================================================

TEST_CASE("MHC2 matrix: white balance gains identity") {
    // WB gains of 1.0 should produce same result as no gains
    float mhcNoWB[12], mhcWithWB[12];
    float gains[3] = { 1.0f, 1.0f, 1.0f };
    ComputeMHC2Matrix(kSRGB, kSRGB, false, mhcNoWB);
    ComputeMHC2Matrix(kSRGB, kSRGB, false, mhcWithWB, gains);
    for (int i = 0; i < 12; i++) {
        CHECK(mhcWithWB[i] == doctest::Approx(mhcNoWB[i]).epsilon(1e-5));
    }
}

TEST_CASE("MHC2 matrix: white balance gains scale the as-applied white response") {
    // Post-fix the emitted SDR matrix is in the sRGB XYZ basis (S*intended*inv(S)), so its raw rows
    // are NOT the white response — the gains are a clean diagonal only AFTER Windows' inv(S)*..*S
    // wrap. With src==display==sRGB the as-applied transform is exactly diag(gains).
    float mhc[12];
    float gains[3] = { 1.1f, 1.0f, 0.9f };
    ComputeMHC2Matrix(kSRGB, kSRGB, false, mhc, gains);
    float Memit[9]; tExtract3x3(mhc, Memit);

    float S[9], Sinv[9];
    REQUIRE(tBuildRGBtoXYZ(kSRGB, S));
    REQUIRE(MatInv3(S, Sinv));
    float tmp[9], applied[9];
    tMatMul3(Sinv, Memit, tmp);
    tMatMul3(tmp, S, applied);

    // SDR keeps the white reachable: the gains come out divided by their max (1.1) — a pure
    // luminance scale, same white chromaticity, no channel above 1 at full drive.
    float white[3] = { 1.0f, 1.0f, 1.0f };
    float outv[3]; MatVecMul3(applied, white, outv);
    CHECK(outv[0] == doctest::Approx(1.0f).epsilon(2e-3));         // R gain 1.1 / 1.1
    CHECK(outv[1] == doctest::Approx(1.0f / 1.1f).epsilon(2e-3));  // G gain
    CHECK(outv[2] == doctest::Approx(0.9f / 1.1f).epsilon(2e-3));  // B gain
    // The emitted matrix itself is non-diagonal (carries the basis conjugation).
    CHECK(std::fabs(Memit[1]) + std::fabs(Memit[2]) > 1e-3f);
}

TEST_CASE("MHC2 matrix: white balance + primaries combined") {
    // Verify matrix encodes both gamut mapping AND white shift
    float mhcPrimOnly[12], mhcBoth[12];
    float gains[3] = { 1.05f, 1.0f, 0.95f };
    ComputeMHC2Matrix(kSRGB, kP3D65, false, mhcPrimOnly);
    ComputeMHC2Matrix(kSRGB, kP3D65, false, mhcBoth, gains);
    // Results should differ (WB modifies the matrix)
    bool same = true;
    for (int i = 0; i < 12; i++) {
        if (fabsf(mhcBoth[i] - mhcPrimOnly[i]) > 1e-5f) { same = false; break; }
    }
    CHECK(!same);
    // Column 4 should still be zero
    CHECK(mhcBoth[3] == 0.0f);
    CHECK(mhcBoth[7] == 0.0f);
    CHECK(mhcBoth[11] == 0.0f);
}

namespace {
void tXyOf(const float XYZ[3], float& x, float& y) {
    const float s = XYZ[0] + XYZ[1] + XYZ[2];
    x = XYZ[0] / s;
    y = XYZ[1] / s;
}
// White (1,1,1) through the as-applied transform, then the display's own RGB->XYZ.
void tAchievedWhite(const float asApplied9[9], const DisplayPrimariesData& display, float drive[3], float XYZ[3]) {
    const float white[3] = { 1.0f, 1.0f, 1.0f };
    MatVecMul3(asApplied9, white, drive);
    float toXYZ[9];
    REQUIRE(tBuildRGBtoXYZ(display, toXYZ));
    MatVecMul3(toXYZ, drive, XYZ);
}
}  // namespace

TEST_CASE("MHC2 matrix: SDR white-balance target reachable at full drive (audit T1.6)") {
    // Every SDR white move puts full-drive white EXACTLY on the target chromaticity. The white-BALANCE
    // part never pushes a channel above where the primaries-only transform has it: on a D65 display
    // the max drive is exactly 1 (the MHC2 1D LUT is indexed on [0,1]; above 1 clipped from code
    // ~237/255 for D50). A measured native white move keeps its own excess (DLC's refine owns it).
    struct WbCase { const char* name; DisplayPrimariesData display; float wx, wy; };
    const WbCase cases[] = {
        { "sRGB display, no white move", kSRGB, 0.3127f, 0.3290f },
        { "sRGB display -> D50", kSRGB, 0.3457f, 0.3585f },
        { "sRGB display -> D55", kSRGB, 0.3324f, 0.3474f },
        { "sRGB display -> D60 (ACES)", kSRGB, 0.32168f, 0.33767f },
        { "sRGB display -> 9300 K", kSRGB, 0.2831f, 0.2971f },
        { "native-white panel -> D65", kPaNative, 0.3127f, 0.3290f },
        { "native-white panel -> D50", kPaNative, 0.3457f, 0.3585f },
        { "P3 display -> D50", kP3D65, 0.3457f, 0.3585f },
    };
    for (const auto& c : cases) {
        INFO(c.name);
        MHC2ProfileParams p;
        p.isHDR = false;
        p.primariesEnabled = true;
        p.displayPrimaries = c.display;
        const bool hasWB = !(std::fabs(c.wx - 0.3127f) < 1e-4f && std::fabs(c.wy - 0.3290f) < 1e-4f);
        if (hasWB) REQUIRE(MhcWhiteBalanceGains(MhcSourcePrimaries(p), c.wx, c.wy, p.whiteBalanceGains));

        float mhc[12], asApplied9[9], scale = 0.0f;
        ComputeMHC2Matrix(MhcSourcePrimaries(p), c.display, false, mhc, hasWB ? p.whiteBalanceGains : nullptr,
                          asApplied9, &scale);
        float drive[3], XYZ[3];
        tAchievedWhite(asApplied9, c.display, drive, XYZ);
        const float maxDrive = (std::max)({ drive[0], drive[1], drive[2] });
        // The primaries-only (no white balance) drive of the same display: the allowed ceiling.
        float baseMhc[12], base9[9], baseDrive[3], baseXYZ[3];
        ComputeMHC2Matrix(MhcSourcePrimaries(p), c.display, false, baseMhc, nullptr, base9);
        tAchievedWhite(base9, c.display, baseDrive, baseXYZ);
        const float ceiling = (std::max)({ baseDrive[0], baseDrive[1], baseDrive[2], 1.0f });
        CHECK(maxDrive <= ceiling * (1.0f + 1e-6f));
        float x, y;
        tXyOf(XYZ, x, y);
        CHECK(std::fabs(x - c.wx) < 1e-5f);
        CHECK(std::fabs(y - c.wy) < 1e-5f);
        // The reported scale is the one applied, and the pure helper agrees with it.
        CHECK(scale == doctest::Approx(MhcSdrWhiteScale(p)).epsilon(1e-6));
        if (scale < 1.0f) CHECK(maxDrive == doctest::Approx(ceiling).epsilon(1e-5));   // white sits at the top
        if (!hasWB) CHECK(scale == 1.0f);   // primaries-only: unchanged (DLC's matrix twin stays exact)
    }
    // On a D65 display a white-balance target never drives a channel above 1.
    MHC2ProfileParams p;
    p.isHDR = false;
    REQUIRE(MhcWhiteBalanceGains(kSRGB, 0.3457f, 0.3585f, p.whiteBalanceGains));
    float mhc[12], a9[9], drive[3], XYZ[3];
    ComputeMHC2Matrix(kSRGB, kSRGB, false, mhc, p.whiteBalanceGains, a9);
    tAchievedWhite(a9, kSRGB, drive, XYZ);
    CHECK((std::max)({ drive[0], drive[1], drive[2] }) == doctest::Approx(1.0f).epsilon(1e-5));
    CHECK(MhcSdrWhiteScale(p) == doctest::Approx(1.0f / 1.1765f).epsilon(2e-3));   // D50: R gain 1.1765
}

TEST_CASE("MHC2 matrix: HDR white move is not scaled (linear headroom)") {
    float mhc[12], asApplied9[9], scale = 0.0f;
    ComputeMHC2Matrix(kPaNativeD65, kPaNative, true, mhc, nullptr, asApplied9, &scale);
    CHECK(scale == 1.0f);
    CHECK(asApplied9[4] == doctest::Approx(1.0341f).epsilon(2e-3));   // G gain above 1 stays
    MHC2ProfileParams p;
    p.isHDR = true;
    CHECK(MhcSdrWhiteScale(p) == 1.0f);
}

TEST_CASE("MHC2 matrix: HDR white balance is solved in the native source basis (audit T1.15 / F01.9)") {
    // HDR with measured primaries builds the matrix from the panel's NATIVE primaries (D65 white). The
    // white-balance gains must be solved in that basis; solving them in BT.2020 (the old hand-typed
    // inverse) and scaling native columns with them missed the target white.
    MHC2ProfileParams p;
    p.isHDR = true;
    p.primariesEnabled = true;
    p.displayPrimaries = kPaNative;
    const float wx = 0.3457f, wy = 0.3585f;   // D50 target
    const DisplayPrimariesData src = MhcSourcePrimaries(p);
    CHECK(src.Wx == 0.3127f);
    CHECK(src.Rx == kPaNative.Rx);
    float gains[3];
    REQUIRE(MhcWhiteBalanceGains(src, wx, wy, gains));

    float mhc[12], asApplied9[9];
    ComputeMHC2Matrix(src, kPaNative, true, mhc, gains, asApplied9);
    float drive[3], XYZ[3], x, y;
    tAchievedWhite(asApplied9, kPaNative, drive, XYZ);
    tXyOf(XYZ, x, y);
    CHECK(std::fabs(x - wx) < 1e-5f);
    CHECK(std::fabs(y - wy) < 1e-5f);

    // The old BT.2020-basis gains on the same native source land measurably off target.
    float oldGains[3];
    REQUIRE(MhcWhiteBalanceGains(kBT2020, wx, wy, oldGains));
    ComputeMHC2Matrix(src, kPaNative, true, mhc, oldGains, asApplied9);
    tAchievedWhite(asApplied9, kPaNative, drive, XYZ);
    tXyOf(XYZ, x, y);
    CHECK(std::hypot(x - wx, y - wy) > 1e-3f);
}

TEST_CASE("MHC2 white balance gains: degenerate inputs leave unit gains") {
    float g[3] = { 7, 7, 7 };
    CHECK_FALSE(MhcWhiteBalanceGains(kSRGB, 0.3f, 0.0f, g));
    CHECK(g[0] == 1.0f); CHECK(g[1] == 1.0f); CHECK(g[2] == 1.0f);
    CHECK_FALSE(MhcWhiteBalanceGains(kSRGB, 0.6f, 0.5f, g));   // x + y >= 1
    // D65 on an sRGB source is unit gains (to float precision)
    REQUIRE(MhcWhiteBalanceGains(kSRGB, 0.3127f, 0.3290f, g));
    for (float v : g) CHECK(v == doctest::Approx(1.0f).epsilon(1e-4));
}

// ============================================================================
// SECTION: Desktop Gamma HDR LUT
// ============================================================================

TEST_CASE("Desktop gamma: HDR LUT SDR range corrected") {
    MHC2ProfileParams paramsNoDG;
    paramsNoDG.isHDR = true;
    paramsNoDG.peakNits = 1000.0f;
    paramsNoDG.primariesEnabled = false;
    paramsNoDG.grayscaleEnabled = false;
    paramsNoDG.grayscale.enabled = false;
    paramsNoDG.desktopGammaEnabled = false;

    MHC2ProfileParams paramsDG = paramsNoDG;
    paramsDG.desktopGammaEnabled = true;

    std::vector<uint8_t> dataNoDG, dataDG;
    REQUIRE(GenerateMHC2Profile(paramsNoDG, dataNoDG));
    REQUIRE(GenerateMHC2Profile(paramsDG, dataDG));

    CHECK(dataNoDG.size() > 128);
    CHECK(dataDG.size() > 128);
    // Desktop gamma version has different LUT data
    CHECK(dataNoDG != dataDG);
}

TEST_CASE("Desktop gamma: sRGB to 2.2 conversion at SDR") {
    // Verify the math: sRGB OETF then pow(2.2) should darken relative to PQ identity
    float sdrLinear = 0.5f;  // 50% linear light at 40 nits
    float srgbEncoded = SrgbOETF(sdrLinear);
    float gamma22 = powf(srgbEncoded, 2.2f);
    // sRGB OETF of 0.5 ≈ 0.735, pow(0.735, 2.2) ≈ 0.514
    // So gamma22 should be close to but slightly above sdrLinear (sRGB→2.2 at midtone)
    CHECK(gamma22 > 0.4f);
    CHECK(gamma22 < 0.6f);
    // Convert to PQ and back
    float pqOriginal = PqOETF(sdrLinear * 80.0f / 10000.0f);
    float pqCorrected = PqOETF(gamma22 * 80.0f / 10000.0f);
    // They should differ (correction is applied)
    CHECK(pqOriginal != doctest::Approx(pqCorrected).epsilon(1e-4));
}

// ============================================================================
// SECTION: Correction Grayscale Composition
// ============================================================================

TEST_CASE("Correction grayscale: SDR composition on identity base") {
    // Base grayscale = identity, correction grayscale = non-trivial
    // Result should equal just the correction grayscale applied
    MHC2ProfileParams params;
    params.isHDR = false;
    params.primariesEnabled = false;
    params.grayscaleEnabled = false;
    params.grayscale.enabled = false;

    // Set up correction grayscale with a midtone boost
    params.correctionGrayscaleEnabled = true;
    params.correctionGrayscale.enabled = true;
    params.correctionGrayscale.pointCount = 20;
    params.correctionGrayscale.initLinear();
    // Darken midpoint
    params.correctionGrayscale.points[10] = params.correctionGrayscale.points[10] * 0.9f;
    for (int i = 0; i < 20; i++) {
        params.correctionGrayscale.pointsR[i] = params.correctionGrayscale.points[i];
        params.correctionGrayscale.pointsG[i] = params.correctionGrayscale.points[i];
        params.correctionGrayscale.pointsB[i] = params.correctionGrayscale.points[i];
    }

    std::vector<uint8_t> profileData;
    bool ok = GenerateMHC2Profile(params, profileData);
    CHECK(ok);
    CHECK(profileData.size() > 128);

    // Verify correction changes the LUT vs no correction
    MHC2ProfileParams paramsNone;
    paramsNone.isHDR = false;
    paramsNone.primariesEnabled = false;
    paramsNone.grayscaleEnabled = false;
    paramsNone.grayscale.enabled = false;
    paramsNone.correctionGrayscaleEnabled = false;
    std::vector<uint8_t> noCorr;
    REQUIRE(GenerateMHC2Profile(paramsNone, noCorr));
    CHECK(profileData != noCorr);
}

TEST_CASE("Correction grayscale: HDR composition on identity base") {
    MHC2ProfileParams params;
    params.isHDR = true;
    params.peakNits = 1000.0f;
    params.primariesEnabled = false;
    params.grayscaleEnabled = false;
    params.grayscale.enabled = false;

    // Non-trivial correction grayscale
    params.correctionGrayscaleEnabled = true;
    params.correctionGrayscale.enabled = true;
    params.correctionGrayscale.pointCount = 20;
    params.correctionGrayscale.peakNits = 1000.0f;
    params.correctionGrayscale.initLinearPQ();
    params.correctionGrayscale.points[10] = params.correctionGrayscale.points[10] * 0.95f;
    for (int i = 0; i < 20; i++) {
        params.correctionGrayscale.pointsR[i] = params.correctionGrayscale.points[i];
        params.correctionGrayscale.pointsG[i] = params.correctionGrayscale.points[i];
        params.correctionGrayscale.pointsB[i] = params.correctionGrayscale.points[i];
    }

    std::vector<uint8_t> profileData;
    bool ok = GenerateMHC2Profile(params, profileData);
    CHECK(ok);
    CHECK(profileData.size() > 128);
}

TEST_CASE("Correction grayscale + desktop gamma combined HDR") {
    // Both desktop gamma and correction grayscale enabled
    MHC2ProfileParams params;
    params.isHDR = true;
    params.peakNits = 1000.0f;
    params.primariesEnabled = false;
    params.desktopGammaEnabled = true;

    params.correctionGrayscaleEnabled = true;
    params.correctionGrayscale.enabled = true;
    params.correctionGrayscale.pointCount = 20;
    params.correctionGrayscale.peakNits = 1000.0f;
    params.correctionGrayscale.initLinearPQ();
    for (int i = 0; i < 20; i++) {
        params.correctionGrayscale.pointsR[i] = params.correctionGrayscale.points[i];
        params.correctionGrayscale.pointsG[i] = params.correctionGrayscale.points[i];
        params.correctionGrayscale.pointsB[i] = params.correctionGrayscale.points[i];
    }

    std::vector<uint8_t> profileData;
    bool ok = GenerateMHC2Profile(params, profileData);
    CHECK(ok);
    CHECK(profileData.size() > 128);
}

// ============================================================================
// Identity (neutral) MHC2 profile — associated in place of a removed/disabled profile
// ============================================================================

// Locate an ICC tag (offset/size) by its 4-char signature.
static bool tFindTag(const std::vector<uint8_t>& data, const char sig[4], uint32_t& off, uint32_t& size) {
    if (data.size() < 132) return false;
    const uint32_t want = ((uint32_t)(uint8_t)sig[0] << 24) | ((uint32_t)(uint8_t)sig[1] << 16) |
                          ((uint32_t)(uint8_t)sig[2] << 8)  |  (uint32_t)(uint8_t)sig[3];
    uint32_t tagCount = ReadBE32(data.data() + 128);
    for (uint32_t i = 0; i < tagCount; i++) {
        const uint8_t* e = data.data() + 132 + i * 12;
        if (e + 12 > data.data() + data.size()) return false;
        if (ReadBE32(e) == want) { off = ReadBE32(e + 4); size = ReadBE32(e + 8); return true; }
    }
    return false;
}

TEST_CASE("Identity MHC profile: stable per display/mode name") {
    // Keyed by the persistent [Display<slot>] settings slot (stable across enumeration reorders /
    // hot-plug, unique per physical panel); the monitor index is only the unidentified fallback.
    CHECK(MhcIdentityProfileName(3, 0, false) == L"DesktopLUT_Display3_SDR_Identity.icm");
    CHECK(MhcIdentityProfileName(3, 1, true)  == L"DesktopLUT_Display3_HDR_Identity.icm");
    CHECK(MhcIdentityProfileName(0, 5, true)  == L"DesktopLUT_Display0_HDR_Identity.icm");
    CHECK(MhcIdentityProfileName(-1, 0, false) == L"DesktopLUT_Mon0_SDR_Identity.icm");
    CHECK(MhcIdentityProfileName(-1, 12, true) == L"DesktopLUT_Mon12_HDR_Identity.icm");
    // The monitor index does not matter once a slot exists (a reorder must not rename/rewrite it).
    CHECK(MhcIdentityProfileName(7, 0, true) == MhcIdentityProfileName(7, 2, true));
    // Deterministic: same inputs -> same name (no timestamp churn in the color dir).
    CHECK(MhcIdentityProfileName(-1, 3, false) == MhcIdentityProfileName(-1, 3, false));
}

TEST_CASE("Identity MHC profile: name recognizer") {
    for (int slot : {-1, 0, 4, 42}) {
        for (int mon : {0, 1, 7}) {
            for (bool hdr : {false, true}) {
                bool outHdr = !hdr;
                CHECK(IsMhcIdentityProfileName(MhcIdentityProfileName(slot, mon, hdr), &outHdr));
                CHECK(outHdr == hdr);
            }
        }
    }
    CHECK(IsMhcIdentityProfileName(L"DesktopLUT_Mon1_HDR_Identity.icm"));
    CHECK(IsMhcIdentityProfileName(L"DesktopLUT_Display10_SDR_Identity.icm"));
    // Real / transient DesktopLUT profiles are NOT identity profiles (sweep + cleanup rules).
    CHECK_FALSE(IsMhcIdentityProfileName(L"DesktopLUT_Mon0_HDR_123456789.icm"));
    CHECK_FALSE(IsMhcIdentityProfileName(L"DesktopLUT_Mon0_SDR_P4_123456789.icm"));
    CHECK_FALSE(IsMhcIdentityProfileName(L"DesktopLUT_Mon0_SDR_Passthru_123456789.icm"));
    CHECK_FALSE(IsMhcIdentityProfileName(L"DesktopLUT_Mon_SDR_Identity.icm"));        // no key
    CHECK_FALSE(IsMhcIdentityProfileName(L"DesktopLUT_Display_HDR_Identity.icm"));    // no key
    CHECK_FALSE(IsMhcIdentityProfileName(L"DesktopLUT_MonX_SDR_Identity.icm"));       // non-digit key
    CHECK_FALSE(IsMhcIdentityProfileName(L"DesktopLUT_Mon1_P3_HDR_Identity.icm"));    // extra token
    CHECK_FALSE(IsMhcIdentityProfileName(L"DesktopLUT_Mon1_XDR_Identity.icm"));
    CHECK_FALSE(IsMhcIdentityProfileName(L"Other_Mon1_SDR_Identity.icm"));
    CHECK_FALSE(IsMhcIdentityProfileName(L""));
}

TEST_CASE("Identity MHC profile: HDR peak metadata is the removed profile's, never the Windows tone map's 10000") {
    const float kDefault = MHC2ProfileParams().peakNits;
    MonitorSettings ms;
    // (1) Nothing configured -> the params default.
    CHECK(MhcIdentityPeakNits(ms, true) == kDefault);
    // (2) The removed HDR profile carried a configured peak (e.g. DLC's set_base_lut cube) -> that.
    ms.hdrMHC.sourceFilePath = L"C:/nonexistent/base.cube";
    ms.hdrMHC.baseGrayscale.peakNits = 1450.0f;
    CHECK(MhcIdentityPeakNits(ms, true) == 1450.0f);
    // (3) The bypass in force: still the panel's. The identity profile outlives DesktopLUT (after a Remove, across an
    // exit and a reboot) and Windows re-applies its tags at every association; while 10000 is wanted the DisplayConfig
    // override carries it over the identity.
    ms.hdrMHC.reportPeakMax = true;
    CHECK(MhcIdentityPeakNits(ms, true) == 1450.0f);
    // SDR: unused (the writer pins 80) but stays the MHC's.
    ms.sdrMHC.reportPeakMax = true;
    CHECK(MhcIdentityPeakNits(ms, false) == MhcProfileMetadataPeakNits(ms.sdrMHC, false));
}

TEST_CASE("Windows tone map: the bypass variant changes the luminance tags only, never the curves") {
    // The imported 1D cube (DLC's base), found from the repository root or the test binary's folder.
    std::wstring cube = L"tests/fixtures/test_1d.cube";
    if (GetFileAttributesW(cube.c_str()) == INVALID_FILE_ATTRIBUTES) cube = L"../../tests/fixtures/test_1d.cube";
    // 0 base curve, 1 + fine-tune, 2 + desktop gamma at a 116-nit SDR white, 3 the imported 1D cube + fine-tune + DG.
    for (int variant : { 0, 1, 2, 3 }) {
        CAPTURE(variant);
        const bool corr = variant >= 1;
        MHCSettings m;
        m.enabled = true;
        m.primariesEnabled = true;
        m.primariesPreset = 0;
        m.baseGrayscale.enabled = true;
        m.baseGrayscale.pointCount = 20;
        m.baseGrayscale.initLinearPQ();
        m.baseGrayscale.peakNits = 1729.26f;
        m.baseGrayscale.points[3] *= 1.03f;   // a real curve, scaled to the panel's peak
        if (corr) {
            m.correctionGrayscale.enabled = true;
            m.correctionGrayscale.pointCount = 20;
            m.correctionGrayscale.initLinearPQ();
            m.correctionGrayscale.peakNits = 1729.26f;
            m.correctionGrayscale.points[5] *= 0.98f;
        }
        if (variant >= 2) {
            m.desktopGammaEnabled = true;
            m.dgSdrWhiteNits = 116.0f;
        }
        if (variant == 3) {
            if (GetFileAttributesW(cube.c_str()) == INVALID_FILE_ATTRIBUTES) { WARN("test_1d.cube not found"); continue; }
            m.sourceFilePath = cube;
            m.sourceIs1DCube = true;
        }
        const uint8_t panelPerm = ComputeMhcPermutation(m, true);
        CHECK((panelPerm & MHCSettings::PERM_PEAK_MAX) == 0);
        m.reportPeakMax = true;
        const uint8_t maxPerm = ComputeMhcPermutation(m, true);
        CHECK(maxPerm == (panelPerm | MHCSettings::PERM_PEAK_MAX));
        CHECK((ComputeMhcPermutation(m, false) & MHCSettings::PERM_PEAK_MAX) == 0);   // HDR only

        MHC2ProfileParams panel, max;
        REQUIRE(BuildMHC2ParamsForPerm(m, true, 0, panelPerm, panel));
        REQUIRE(BuildMHC2ParamsForPerm(m, true, 0, maxPerm, max));
        CHECK(MhcReportedPeakNits(panel) == doctest::Approx(1729.26f));
        CHECK(MhcReportedPeakNits(max) == kWindowsToneMapBypassNits);
        CHECK(max.peakNits == panel.peakNits);   // the curves' scale stays the panel's

        // The same 1D LUTs and matrix, bit for bit: only the lumi and MHC2 luminance fields differ.
        MhcScanout a, b;
        REQUIRE(ComputeMhcScanout(panel, a));
        REQUIRE(ComputeMhcScanout(max, b));
        REQUIRE(a.lutSize == b.lutSize);
        for (int ch = 0; ch < 3; ch++) CHECK(a.lut[ch] == b.lut[ch]);
        for (int k = 0; k < 12; k++) CHECK(a.emit[k] == b.emit[k]);
        std::vector<uint8_t> pa, pb;
        REQUIRE(GenerateMHC2Profile(panel, pa));
        REQUIRE(GenerateMHC2Profile(max, pb));
        REQUIRE(pa.size() == pb.size());
        int differing = 0;
        for (size_t i = 0; i < pa.size(); i++)
            if (i < 84 || i >= 100) differing += pa[i] != pb[i];   // not the header's profile ID (an MD5 of the rest)
        CHECK(differing > 0);
        CHECK(differing <= 8);   // two s15Fixed16 values (lumi Y, MHC2 max luminance), at most 4 bytes each

        TempFile tmp(L"_test_peak_max.icm");
        REQUIRE(WriteMHC2Profile(pb, tmp.path));
        ICCProfileData icc;
        REQUIRE(ReadICCProfile(tmp.path, icc));
        REQUIRE(icc.hasLuminance);
        CHECK(icc.luminance == doctest::Approx(kWindowsToneMapBypassNits).epsilon(0.0001));
    }
    // The live edit's identity scanout (EngagePassthroughScanout: both stages bypassed, the active variant's peak
    // bit kept): identity curves, the bypass's tags.
    MHCSettings m;
    m.enabled = true;
    m.baseGrayscale.enabled = true;
    m.baseGrayscale.pointCount = 20;
    m.baseGrayscale.initLinearPQ();
    m.baseGrayscale.peakNits = 1729.26f;
    MHC2ProfileParams pass;
    REQUIRE(BuildMHC2ParamsForPerm(m, true, 0, (uint8_t)(MHCSettings::PERM_NOPRIM | MHCSettings::PERM_NOGRAY |
                                                         MHCSettings::PERM_PEAK_MAX), pass));
    CHECK(MhcReportedPeakNits(pass) == kWindowsToneMapBypassNits);
    CHECK(pass.peakNits == doctest::Approx(1729.26f));
    CHECK_FALSE(pass.grayscaleEnabled);
}

TEST_CASE("Identity MHC profile: identity matrix + identity LUTs + mode metadata (SDR and HDR)") {
    for (bool hdr : {false, true}) {
        CAPTURE(hdr);
        MHC2ProfileParams params = BuildIdentityMHC2Params(hdr, 1600.0f, L"TestMon (identity)");
        CHECK(params.isHDR == hdr);
        CHECK_FALSE(params.primariesEnabled);
        CHECK_FALSE(params.grayscale.enabled);
        CHECK_FALSE(params.hasPerChannelTRC);
        CHECK_FALSE(params.hasPrecomputedCorrection);
        CHECK_FALSE(params.desktopGammaEnabled);
        CHECK_FALSE(params.correctionGrayscaleEnabled);

        std::vector<uint8_t> data;
        REQUIRE(GenerateMHC2Profile(params, data));

        uint32_t off = 0, size = 0;
        REQUIRE(tFindTag(data, "MHC2", off, size));
        const uint8_t* t = data.data() + off;
        const uint32_t lutSize = ReadBE32(t + 8);
        CHECK(lutSize == (hdr ? 4096u : 1024u));
        // MinCLL / MaxCLL as the mode's normal profile carries them.
        CHECK(ReadS15Fixed16(t + 12) == doctest::Approx(hdr ? 0.005f : 0.5f).epsilon(1e-3));
        CHECK(ReadS15Fixed16(t + 16) == doctest::Approx(hdr ? 1600.0f : 80.0f).epsilon(1e-4));

        // 3x4 matrix = identity (after the mode's XYZ-basis conjugation).
        const uint32_t matOff = ReadBE32(t + 20);
        const float id12[12] = {1,0,0,0, 0,1,0,0, 0,0,1,0};
        for (int i = 0; i < 12; i++)
            CHECK(std::fabs(ReadS15Fixed16(t + matOff + i * 4) - id12[i]) < 1e-4f);

        // Each channel's 1D LUT = identity ramp.
        for (int ch = 0; ch < 3; ch++) {
            const uint32_t lutOff = ReadBE32(t + 24 + ch * 4);
            const uint8_t* lut = t + lutOff + 8;   // skip 'sf32' + reserved
            float maxErr = 0.0f;
            for (uint32_t j = 0; j < lutSize; j++) {
                float expect = (float)j / (float)(lutSize - 1);
                maxErr = (std::max)(maxErr, std::fabs(ReadS15Fixed16(lut + j * 4) - expect));
            }
            CHECK(maxErr < 1e-4f);
        }

        // lumi tag Y = peak (HDR) / 80 (SDR).
        REQUIRE(tFindTag(data, "lumi", off, size));
        CHECK(ReadS15Fixed16(data.data() + off + 12) == doctest::Approx(hdr ? 1600.0f : 80.0f).epsilon(1e-4));
    }
}

TEST_CASE("Identity MHC profile: invalid peak keeps the default HDR metadata") {
    MHC2ProfileParams d;
    CHECK(BuildIdentityMHC2Params(true, 0.0f, L"M").peakNits == d.peakNits);
    CHECK(BuildIdentityMHC2Params(true, -5.0f, L"M").peakNits == d.peakNits);
    CHECK(BuildIdentityMHC2Params(true, NAN, L"M").peakNits == d.peakNits);
    CHECK(BuildIdentityMHC2Params(true, 850.0f, L"M").peakNits == 850.0f);
}

TEST_CASE("Identity MHC profile: metadata peak mirrors the normal profile's (MhcProfileMetadataPeakNits)") {
    const float kDefault = MHC2ProfileParams().peakNits;
    MHCSettings m;
    m.baseGrayscale.peakNits = 1234.0f;
    // Nothing configured -> the params default.
    CHECK(MhcProfileMetadataPeakNits(m, true) == kDefault);
    // Base grayscale enabled but empty -> still the default (BuildMHC2Params' safety branch).
    m.baseGrayscale.enabled = true;
    m.baseGrayscale.points.clear();
    CHECK(MhcProfileMetadataPeakNits(m, true) == kDefault);
    // Base grayscale enabled with points -> the configured peak.
    m.baseGrayscale.points.assign(20, 0.5f);
    CHECK(MhcProfileMetadataPeakNits(m, true) == 1234.0f);
    // Source file (ICC / 1D cube, e.g. DLC's set_base_lut) -> the configured peak regardless.
    MHCSettings f;
    f.baseGrayscale.peakNits = 777.0f;
    f.sourceFilePath = L"C:/nonexistent/base.cube";
    CHECK(MhcProfileMetadataPeakNits(f, true) == 777.0f);
}

// T1.16: an imported source file (1D cube / SDR ICC) that can no longer be read used to bake an identity
// curve silently; BuildMHC2Params now reports it so every generator keeps the installed profile.
TEST_CASE("BuildMHC2Params: an unreadable imported source file is reported, not baked as identity") {
    MHCSettings m;
    m.enabled = true;
    MHC2ProfileParams p;
    CHECK(BuildMHC2Params(m, /*isHDR=*/false, 0, p));   // no source file: fine

    m.sourceFilePath = L"Z:/definitely/not/here/source.icc";
    m.sourceIs1DCube = false;
    MHC2ProfileParams icc;
    CHECK_FALSE(BuildMHC2Params(m, /*isHDR=*/false, 0, icc));

    m.sourceFilePath = L"Z:/definitely/not/here/curves.cube";
    m.sourceIs1DCube = true;
    MHC2ProfileParams cube;
    CHECK_FALSE(BuildMHC2Params(m, /*isHDR=*/true, 0, cube));

    // HDR + ICC: the TRC is deliberately not used (only primaries/luminance, stored at import), so the
    // file is not read and its absence is no failure.
    m.sourceIs1DCube = false;
    MHC2ProfileParams hdrIcc;
    CHECK(BuildMHC2Params(m, /*isHDR=*/true, 0, hdrIcc));
}

// OLED plan 2026-10-16 §2.1 (F-A): Windows reads `lumi` as the display's max FULL-FRAME luminance and the MHC2 tag as
// its peak. The profile used to put the peak in both (DXGI reported "1729 incl. full-frame" on the PA32; ~250 on a
// QD-OLED is the truth). Under the Windows tone map bypass lumi keeps the reported 10000 (Q3); unknown keeps the peak.
TEST_CASE("MHC lumi: full-frame luminance, the bypass keeps the reported peak, unknown keeps today's bytes") {
    auto tags = [](const MHC2ProfileParams& p, float& lumi, float& maxCll, std::vector<uint8_t>& data) {
        REQUIRE(GenerateMHC2Profile(p, data));
        uint32_t off = 0, size = 0;
        REQUIRE(tFindTag(data, "lumi", off, size));
        lumi = ReadS15Fixed16(data.data() + off + 12);
        REQUIRE(tFindTag(data, "MHC2", off, size));
        maxCll = ReadS15Fixed16(data.data() + off + 16);
    };
    MHC2ProfileParams base = BuildIdentityMHC2Params(true, 1000.0f, L"OLED");
    float lumi = 0, maxCll = 0;
    std::vector<uint8_t> before, after;
    tags(base, lumi, maxCll, before);
    CHECK(lumi == doctest::Approx(1000.0f).epsilon(1e-4));          // unknown: the peak, as before
    CHECK(MhcLumiNits(base) == 1000.0f);

    MHC2ProfileParams ff = base;
    ff.fullFrameNits = 250.0f;
    tags(ff, lumi, maxCll, after);
    CHECK(lumi == doctest::Approx(250.0f).epsilon(1e-4));           // full-frame in lumi...
    CHECK(maxCll == doctest::Approx(1000.0f).epsilon(1e-4));        // ...the peak stays in MHC2
    CHECK(before.size() == after.size());                          // only the lumi value moved
    size_t diff = 0;
    for (size_t i = 0; i < before.size(); i++) diff += before[i] != after[i];
    CHECK(diff <= 4 + 16 + 12);                                    // lumi Y + the header's MD5 profile ID + creation time

    MHC2ProfileParams bypass = ff;
    bypass.reportedPeakNits = kWindowsToneMapBypassNits;
    tags(bypass, lumi, maxCll, after);
    CHECK(lumi == doctest::Approx(kWindowsToneMapBypassNits).epsilon(1e-4));
    CHECK(maxCll == doctest::Approx(kWindowsToneMapBypassNits).epsilon(1e-4));

    MHC2ProfileParams above = base;                                // never above the peak, never a bad number
    above.fullFrameNits = 4000.0f;
    CHECK(MhcLumiNits(above) == 1000.0f);
    above.fullFrameNits = NAN;
    CHECK(MhcLumiNits(above) == 1000.0f);
    above.fullFrameNits = -1.0f;
    CHECK(MhcLumiNits(above) == 1000.0f);

    MHC2ProfileParams sdr = BuildIdentityMHC2Params(false, 1000.0f, L"SDR");
    sdr.fullFrameNits = 250.0f;                                    // SDR pins 80 nits
    tags(sdr, lumi, maxCll, after);
    CHECK(lumi == doctest::Approx(80.0f).epsilon(1e-4));
}

// The identity profile DesktopLUT leaves associated after a Remove (gui_mhc.cpp EngageIdentityForDisplay) carried the
// peak in lumi while the display's own HDR profiles carry its full-frame luminance: an OLED (1000 peak / 250 EDID
// frame-average) read MaxFullFrameLuminance 1000 for good after a Remove. The stand-in differs from
// BuildIdentityMHC2Params in the lumi value only (the curves, matrix, MHC2 peak and every other tag stay identical);
// SDR and an undeclared frame-average are BuildIdentityMHC2Params exactly.
TEST_CASE("MHC identity stand-in: lumi carries the full-frame luminance, nothing else moves") {
    auto lumiOf = [](const std::vector<uint8_t>& data, uint32_t& off, uint32_t& size) {
        REQUIRE(tFindTag(data, "lumi", off, size));
        return ReadS15Fixed16(data.data() + off + 12);
    };
    // Bytes that differ between two generations of the same params: creation date/time (24..35), profile ID (84..99).
    auto volatileHeader = [](size_t i) { return (i >= 24 && i < 36) || (i >= 84 && i < 100); };

    const MHC2ProfileParams id = BuildIdentityMHC2Params(true, 1000.0f, L"OLED (identity)");
    const MHC2ProfileParams oled = BuildIdentityStandInMHC2Params(true, 1000.0f, 250.0f, L"OLED (identity)");
    CHECK(oled.fullFrameNits == 250.0f);
    CHECK(MhcLumiNits(oled) == 250.0f);
    CHECK(oled.peakNits == id.peakNits);
    std::vector<uint8_t> a, b;
    REQUIRE(GenerateMHC2Profile(id, a));
    REQUIRE(GenerateMHC2Profile(oled, b));
    REQUIRE(a.size() == b.size());
    uint32_t off = 0, size = 0;
    CHECK(lumiOf(a, off, size) == doctest::Approx(1000.0f).epsilon(1e-4));
    CHECK(lumiOf(b, off, size) == doctest::Approx(250.0f).epsilon(1e-4));
    uint32_t mOff = 0, mSize = 0;
    REQUIRE(tFindTag(b, "MHC2", mOff, mSize));
    CHECK(ReadS15Fixed16(b.data() + mOff + 16) == doctest::Approx(1000.0f).epsilon(1e-4));   // the peak stays in MHC2
    size_t outside = 0;
    for (size_t i = 0; i < a.size(); i++)
        if (a[i] != b[i] && !volatileHeader(i) && !(i >= off && i < off + size)) outside++;
    CHECK(outside == 0);

    // Undeclared (0), unreadable (NaN) and SDR: the identity profile's bytes, as before.
    for (const MHC2ProfileParams& same : { BuildIdentityStandInMHC2Params(true, 1000.0f, 0.0f, L"OLED (identity)"),
                                           BuildIdentityStandInMHC2Params(true, 1000.0f, NAN, L"OLED (identity)") }) {
        std::vector<uint8_t> c;
        REQUIRE(GenerateMHC2Profile(same, c));
        REQUIRE(c.size() == a.size());
        size_t diff = 0;
        for (size_t i = 0; i < a.size(); i++) diff += a[i] != c[i] && !volatileHeader(i);
        CHECK(diff == 0);
    }
    const MHC2ProfileParams sdr = BuildIdentityStandInMHC2Params(false, 1000.0f, 250.0f, L"SDR (identity)");
    CHECK(sdr.fullFrameNits == 0.0f);
    std::vector<uint8_t> s0, s1;
    REQUIRE(GenerateMHC2Profile(BuildIdentityMHC2Params(false, 1000.0f, L"SDR (identity)"), s0));
    REQUIRE(GenerateMHC2Profile(sdr, s1));
    REQUIRE(s0.size() == s1.size());
    size_t sdrDiff = 0;
    for (size_t i = 0; i < s0.size(); i++) sdrDiff += s0[i] != s1[i] && !volatileHeader(i);
    CHECK(sdrDiff == 0);
}

// ---- Startup MHC pass helpers (mhc.h): the Calibration Loader kick queue, the self-write window, recent associations

TEST_CASE("MhcKickQueue: one kick in flight, later requests fold into one follow-up") {
    MhcKickQueue q;
    const HWND w = reinterpret_cast<HWND>(static_cast<uintptr_t>(0x1234));
    CHECK(q.Request({ w, 0, 0 }));             // nothing in flight: the caller starts it
    CHECK(q.inFlight);
    CHECK_FALSE(q.Request({ w, 0x500, 2 }));   // in flight: folded
    CHECK_FALSE(q.Request({ w, 0, 7 }));       // a later request without a fallback keeps the earlier one's
    CHECK(q.pending);

    MhcKickQueue::Fallback follow;
    CHECK(q.Finish(follow));                   // the one follow-up
    CHECK(follow.msg == 0x500);
    CHECK(follow.wp == 2);
    CHECK(q.inFlight);
    CHECK(q.running.msg == 0x500);
    CHECK_FALSE(q.Finish(follow));             // nothing more: idle
    CHECK_FALSE(q.inFlight);
    CHECK(q.running.msg == 0);

    CHECK(q.Request({ w, 0x600, 1 }));         // idle again: a new run, its own fallback
    CHECK(q.running.msg == 0x600);
    CHECK_FALSE(q.Finish(follow));
}

TEST_CASE("MhcKickQueue: the latest request with a fallback wins; a follow-up without one has none") {
    MhcKickQueue q;
    MhcKickQueue::Fallback follow;
    REQUIRE(q.Request({ nullptr, 0x500, 0 }));
    CHECK_FALSE(q.Request({ nullptr, 0x500, 1 }));
    CHECK_FALSE(q.Request({ nullptr, 0x501, 2 }));
    REQUIRE(q.Finish(follow));
    CHECK(follow.msg == 0x501);
    CHECK(follow.wp == 2);
    CHECK_FALSE(q.Request({ nullptr, 0, 0 }));   // in flight (the follow-up): folded, no fallback asked
    REQUIRE(q.Finish(follow));
    CHECK(follow.msg == 0);                      // not the previous run's
    CHECK_FALSE(q.Finish(follow));
}

TEST_CASE("MhcSelfWriteWindow: nested scopes, then a grace after the last one closes") {
    MhcSelfWriteWindow w;
    CHECK_FALSE(w.Suppressed(1000));
    w.Open();
    CHECK(w.Suppressed(1000));
    w.Open();
    w.Close(1100, 500);                 // an inner scope closing: still open
    CHECK(w.Suppressed(5000));
    w.Close(2000, 500);
    CHECK(w.Suppressed(2000));
    CHECK(w.Suppressed(2499));
    CHECK_FALSE(w.Suppressed(2500));    // a write after the grace is someone else's
    w.Close(3000, 500);                 // an unbalanced close changes nothing
    CHECK_FALSE(w.Suppressed(2600));
}

TEST_CASE("MhcSelfWriteScope: suppresses while open and for the grace after") {
    {
        MhcSelfWriteScope scope;
        CHECK(MhcSelfWriteSuppressed());
    }
    CHECK(MhcSelfWriteSuppressed());   // within kMhcSelfWriteGraceMs of the close
}

TEST_CASE("MhcRecentAssociations: fresh only for the same slot, mode and name, within the window") {
    MhcRecentAssociations log;
    LUID a{}; a.LowPart = 0x10; a.HighPart = 1;
    LUID b{}; b.LowPart = 0x11; b.HighPart = 1;
    log.Record(a, 0, true, L"DesktopLUT_Display1_HDR_x.icm", 10000);
    CHECK(log.IsFresh(a, 0, true, L"DesktopLUT_Display1_HDR_x.icm", 10000, 5000));
    CHECK(log.IsFresh(a, 0, true, L"DesktopLUT_Display1_HDR_x.icm", 15000, 5000));
    CHECK(log.AgeMs(a, 0, true, L"DesktopLUT_Display1_HDR_x.icm", 12500) == 2500);
    CHECK_FALSE(log.IsFresh(a, 0, true, L"DesktopLUT_Display1_HDR_x.icm", 15001, 5000));   // too old
    CHECK_FALSE(log.IsFresh(a, 0, false, L"DesktopLUT_Display1_HDR_x.icm", 10000, 5000));  // the SDR list
    CHECK_FALSE(log.IsFresh(a, 1, true, L"DesktopLUT_Display1_HDR_x.icm", 10000, 5000));   // another source
    CHECK_FALSE(log.IsFresh(b, 0, true, L"DesktopLUT_Display1_HDR_x.icm", 10000, 5000));   // another adapter
    CHECK_FALSE(log.IsFresh(a, 0, true, L"DesktopLUT_Display1_HDR_y.icm", 10000, 5000));   // another profile
    CHECK_FALSE(log.IsFresh(a, 0, true, L"", 10000, 5000));
    CHECK_FALSE(log.IsFresh(a, 0, true, L"DesktopLUT_Display1_HDR_x.icm", 9000, 5000));    // a clock before it

    // A later association replaces the slot's; removing another name leaves it; removing it forgets it.
    log.Record(a, 0, true, L"DesktopLUT_Display1_HDR_y.icm", 11000);
    CHECK_FALSE(log.IsFresh(a, 0, true, L"DesktopLUT_Display1_HDR_x.icm", 11000, 5000));
    log.Forget(a, 0, true, L"DesktopLUT_Display1_HDR_x.icm");
    CHECK(log.IsFresh(a, 0, true, L"DesktopLUT_Display1_HDR_y.icm", 11000, 5000));
    log.Forget(a, 0, true, L"DesktopLUT_Display1_HDR_y.icm");
    CHECK_FALSE(log.IsFresh(a, 0, true, L"DesktopLUT_Display1_HDR_y.icm", 11000, 5000));
}
