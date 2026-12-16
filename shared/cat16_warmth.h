// DesktopLUT - shared/cat16_warmth.h
// Pure CIE CAT16 (2016) perceptual chromatic adaptation matrix generator for circadian warmth filtering.
// Transforms linear Rec.709 / scRGB from D65 white to a Planckian / CIE daylight target CCT (1900K..10000K)
// in CAT16 cone space, with white-peak normalization so SDR white (1,1,1) stays <= 1.0 without channel clipping.
// Standalone header: zero Windows/D3D dependencies. Compiled into DesktopLUT host and tests.
#pragma once

#include <cmath>
#include <stddef.h>

namespace dlut_cat16 {

// Compute CIE 1931 (x, y) chromaticity for a correlated color temperature `kelvin` (1900K..10000K).
// Uses Kang et al. (2002) Planckian locus approximation for 1667K..4000K and CIE D-illuminant daylight
// locus for 4000K..25000K, pinned smoothly to D65 (0.31271, 0.32902) at 6500K.
inline void KelvinToCieXY(double kelvin, double& outX, double& outY) {
    if (!(kelvin > 0.0) || !std::isfinite(kelvin)) {
        outX = 0.31271;
        outY = 0.32902;
        return;
    }
    double T = kelvin;
    if (T < 1900.0) T = 1900.0;
    if (T > 10000.0) T = 10000.0;

    if (std::fabs(T - 6500.0) < 1.0) {
        outX = 0.31271;
        outY = 0.32902;
        return;
    }

    auto planckXY = [](double t, double& px, double& py) {
        const double t2 = t * t;
        const double t3 = t2 * t;
        px = -0.2661239e9 / t3 - 0.2343589e6 / t2 + 0.8776956e3 / t + 0.179910;
        const double x2 = px * px;
        const double x3 = x2 * px;
        if (t <= 2222.0) {
            py = -1.1063814 * x3 - 1.34811020 * x2 + 2.18555832 * px - 0.20219683;
        } else {
            py = -0.9549476 * x3 - 1.37418593 * x2 + 2.09137015 * px - 0.16748867;
        }
    };
    auto daylightXY = [](double t, double& dx, double& dy) {
        const double t2 = t * t;
        const double t3 = t2 * t;
        if (t <= 7000.0) {
            dx = -4.6070e9 / t3 + 2.9678e6 / t2 + 0.09911e3 / t + 0.244063;
        } else {
            dx = -2.0064e9 / t3 + 1.9018e6 / t2 + 0.24748e3 / t + 0.237040;
        }
        dy = -3.000 * dx * dx + 2.870 * dx - 0.275;
    };

    double x = 0.31271;
    double y = 0.32902;
    if (T <= 3800.0) {
        planckXY(T, x, y);
    } else if (T >= 4200.0) {
        daylightXY(T, x, y);
    } else {
        // C1 smoothstep crossfade across 3800K..4200K eliminates the Planckian->D-illuminant step at 4000K.
        double px = 0.0, py = 0.0, dx = 0.0, dy = 0.0;
        planckXY(T, px, py);
        daylightXY(T, dx, dy);
        const double u = (T - 3800.0) / 400.0;
        const double s = u * u * (3.0 - 2.0 * u);
        x = px + (dx - px) * s;
        y = py + (dy - py) * s;
    }
    outX = x;
    outY = y;
}

inline void Mat3Mul(const double A[9], const double B[9], double out[9]) {
    double tmp[9] = {};
    for (int r = 0; r < 3; r++) {
        for (int c = 0; c < 3; c++) {
            tmp[r * 3 + c] = A[r * 3 + 0] * B[0 * 3 + c] +
                             A[r * 3 + 1] * B[1 * 3 + c] +
                             A[r * 3 + 2] * B[2 * 3 + c];
        }
    }
    for (int i = 0; i < 9; i++) out[i] = tmp[i];
}

inline bool Mat3Inv(const double M[9], double out[9]) {
    const double c00 =  (M[4] * M[8] - M[5] * M[7]);
    const double c01 = -(M[3] * M[8] - M[5] * M[6]);
    const double c02 =  (M[3] * M[7] - M[4] * M[6]);
    const double det = M[0] * c00 + M[1] * c01 + M[2] * c02;
    if (!(std::fabs(det) > 1e-12)) return false;
    const double invDet = 1.0 / det;
    out[0] = c00 * invDet;
    out[1] = -(M[1] * M[8] - M[2] * M[7]) * invDet;
    out[2] =  (M[1] * M[5] - M[2] * M[4]) * invDet;
    out[3] = c01 * invDet;
    out[4] =  (M[0] * M[8] - M[2] * M[6]) * invDet;
    out[5] = -(M[0] * M[5] - M[2] * M[3]) * invDet;
    out[6] = c02 * invDet;
    out[7] = -(M[0] * M[7] - M[1] * M[6]) * invDet;
    out[8] =  (M[0] * M[4] - M[1] * M[3]) * invDet;
    return true;
}

// Compute row-major 3x3 linear Rec.709 / scRGB CAT16 circadian adaptation matrix for `targetKelvin`.
// At 6500K (or non-finite / <= 0), outputs the exact 3x3 identity matrix.
// Scales uniformly so max(R_white, G_white, B_white) == 1.0 (white stays inside [0, 1] without clipping).
inline void ComputeCat16WarmthMatrix(float targetKelvin, float outMat[9]) {
    if (!outMat) return;
    auto setIdentity = [&]() {
        outMat[0] = 1.0f; outMat[1] = 0.0f; outMat[2] = 0.0f;
        outMat[3] = 0.0f; outMat[4] = 1.0f; outMat[5] = 0.0f;
        outMat[6] = 0.0f; outMat[7] = 0.0f; outMat[8] = 1.0f;
    };
    if (!std::isfinite(targetKelvin) || targetKelvin <= 0.0f || std::fabs(targetKelvin - 6500.0f) < 1.0f) {
        setIdentity();
        return;
    }

    // Standard sRGB / Rec.709 linear RGB <-> CIE XYZ (D65)
    static const double kRgbToXyz[9] = {
        0.4124564, 0.3575761, 0.1804375,
        0.2126729, 0.7151522, 0.0721750,
        0.0193339, 0.1191920, 0.9503041
    };
    static const double kXyzToRgb[9] = {
         3.2404542, -1.5371385, -0.4985314,
        -0.9692660,  1.8760108,  0.0415560,
         0.0556434, -0.2040259,  1.0572252
    };
    // CIE CAM16 / CAT16 cone-response matrix (Li et al. 2017)
    static const double kCat16[9] = {
         0.401288,  0.650173, -0.051461,
        -0.250268,  1.204414,  0.045854,
        -0.002079,  0.048952,  0.953127
    };
    double invCat16[9] = {};
    if (!Mat3Inv(kCat16, invCat16)) { setIdentity(); return; }

    // Reference D65 XYZ (Y = 1)
    const double xs = 0.31271, ys = 0.32902;
    const double srcXyz[3] = { xs / ys, 1.0, (1.0 - xs - ys) / ys };

    double xt = xs, yt = ys;
    KelvinToCieXY((double)targetKelvin, xt, yt);
    if (!(yt > 1e-6)) { setIdentity(); return; }
    const double dstXyz[3] = { xt / yt, 1.0, (1.0 - xt - yt) / yt };

    double srcLms[3] = {}, dstLms[3] = {};
    for (int r = 0; r < 3; r++) {
        srcLms[r] = kCat16[r * 3 + 0] * srcXyz[0] + kCat16[r * 3 + 1] * srcXyz[1] + kCat16[r * 3 + 2] * srcXyz[2];
        dstLms[r] = kCat16[r * 3 + 0] * dstXyz[0] + kCat16[r * 3 + 1] * dstXyz[1] + kCat16[r * 3 + 2] * dstXyz[2];
        if (!(srcLms[r] > 1e-6) || !(dstLms[r] > 1e-6)) { setIdentity(); return; }
    }

    const double diag[9] = {
        dstLms[0] / srcLms[0], 0.0, 0.0,
        0.0, dstLms[1] / srcLms[1], 0.0,
        0.0, 0.0, dstLms[2] / srcLms[2]
    };

    // M_xyz = inv(CAT16) * diag(dstLms / srcLms) * CAT16
    double tmp1[9], mXyz[9], tmp2[9], mRgb[9];
    Mat3Mul(diag, kCat16, tmp1);
    Mat3Mul(invCat16, tmp1, mXyz);
    // M_rgb = XYZ_to_RGB * M_xyz * RGB_to_XYZ
    Mat3Mul(mXyz, kRgbToXyz, tmp2);
    Mat3Mul(kXyzToRgb, tmp2, mRgb);

    // Peak-normalize white (1,1,1) response so no channel clips above 1.0 on SDR white.
    double maxWhite = 0.0;
    for (int r = 0; r < 3; r++) {
        const double rowSum = mRgb[r * 3 + 0] + mRgb[r * 3 + 1] + mRgb[r * 3 + 2];
        if (rowSum > maxWhite) maxWhite = rowSum;
    }
    const double scale = (maxWhite > 1.0) ? (1.0 / maxWhite) : 1.0;
    for (int i = 0; i < 9; i++) {
        const float v = static_cast<float>(mRgb[i] * scale);
        if (!std::isfinite(v)) { setIdentity(); return; }
        outMat[i] = v;
    }
}

}  // namespace dlut_cat16
