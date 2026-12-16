// DesktopLUT - src/hw_lut_sink.cpp
// Shared tetrahedral 3D LUT resampler and process-wide hardware LUT cleanup coordination.
#include "hw_lut_sink.h"
#include <atomic>
#include <cmath>
#include <iostream>

namespace {
std::atomic<bool> g_hwLutAnyApplied{ false };

inline float Clamp01Safe(float v) {
    if (!(v > 0.0f)) return 0.0f;   // NaN and <= 0 map safely to 0
    return v > 1.0f ? 1.0f : v;
}

void EvalTetrahedralRgba(const std::vector<float>& cube, int N, float r, float g, float b,
                         float& outR, float& outG, float& outB) {
    auto clampIdx = [N](int idx) { return idx < 0 ? 0 : (idx >= N ? N - 1 : idx); };
    const float sx = Clamp01Safe(r) * (float)(N - 1);
    const float sy = Clamp01Safe(g) * (float)(N - 1);
    const float sz = Clamp01Safe(b) * (float)(N - 1);
    const int x0 = clampIdx((int)std::floor(sx));
    const int y0 = clampIdx((int)std::floor(sy));
    const int z0 = clampIdx((int)std::floor(sz));
    const int x1 = (x0 + 1 < N) ? (x0 + 1) : x0;
    const int y1 = (y0 + 1 < N) ? (y0 + 1) : y0;
    const int z1 = (z0 + 1 < N) ? (z0 + 1) : z0;
    const float fx = sx - (float)x0;
    const float fy = sy - (float)y0;
    const float fz = sz - (float)z0;

    auto at = [&](int x, int y, int z, int c) -> float {
        return cube[(((size_t)z * (size_t)N + (size_t)y) * (size_t)N + (size_t)x) * 4u + (size_t)c];
    };

    float res[3] = {};
    for (int c = 0; c < 3; c++) {
        const float c000 = at(x0, y0, z0, c);
        const float c111 = at(x1, y1, z1, c);
        if (fx >= fy) {
            if (fy >= fz)
                res[c] = (1.0f - fx)*c000 + (fx - fy)*at(x1,y0,z0,c) + (fy - fz)*at(x1,y1,z0,c) + fz*c111;
            else if (fx >= fz)
                res[c] = (1.0f - fx)*c000 + (fx - fz)*at(x1,y0,z0,c) + (fz - fy)*at(x1,y0,z1,c) + fy*c111;
            else
                res[c] = (1.0f - fz)*c000 + (fz - fx)*at(x0,y0,z1,c) + (fx - fy)*at(x1,y0,z1,c) + fy*c111;
        } else {
            if (fz >= fy)
                res[c] = (1.0f - fz)*c000 + (fz - fy)*at(x0,y0,z1,c) + (fy - fx)*at(x0,y1,z1,c) + fx*c111;
            else if (fz >= fx)
                res[c] = (1.0f - fy)*c000 + (fy - fz)*at(x0,y1,z0,c) + (fz - fx)*at(x0,y1,z1,c) + fx*c111;
            else
                res[c] = (1.0f - fy)*c000 + (fy - fx)*at(x0,y1,z0,c) + (fx - fz)*at(x1,y1,z0,c) + fz*c111;
        }
    }
    outR = Clamp01Safe(res[0]);
    outG = Clamp01Safe(res[1]);
    outB = Clamp01Safe(res[2]);
}
}  // namespace

bool Resample3DLutTetrahedral(const std::vector<float>& srcRgba, int srcSize,
                              int dstSize, bool blueFastest,
                              std::vector<float>& outRgb) {
    outRgb.clear();
    if (srcSize < 2 || srcSize > 128 || dstSize < 2 || dstSize > 65) return false;
    const size_t expectedSrc = (size_t)srcSize * (size_t)srcSize * (size_t)srcSize * 4u;
    if (srcRgba.size() != expectedSrc) return false;
    for (float v : srcRgba) {
        if (!std::isfinite(v)) return false;
    }

    const size_t dstEntries = (size_t)dstSize * (size_t)dstSize * (size_t)dstSize;
    outRgb.resize(dstEntries * 3u);
    const float denom = (float)(dstSize - 1);

    if (blueFastest) {
        // Intel IGCL ctl_pixtx_3dlut_config_t order: R outer, G middle, B inner -> ((r*N + g)*N + b)
        for (int r = 0; r < dstSize; r++) {
            const float fr = (float)r / denom;
            for (int g = 0; g < dstSize; g++) {
                const float fg = (float)g / denom;
                for (int b = 0; b < dstSize; b++) {
                    const float fb = (float)b / denom;
                    float oR = 0.0f, oG = 0.0f, oB = 0.0f;
                    EvalTetrahedralRgba(srcRgba, srcSize, fr, fg, fb, oR, oG, oB);
                    const size_t idx = (((size_t)r * (size_t)dstSize + (size_t)g) * (size_t)dstSize + (size_t)b) * 3u;
                    outRgb[idx + 0u] = oR;
                    outRgb[idx + 1u] = oG;
                    outRgb[idx + 2u] = oB;
                }
            }
        }
    } else {
        // Standard .cube order: B outer, G middle, R inner -> ((b*N + g)*N + r)
        for (int b = 0; b < dstSize; b++) {
            const float fb = (float)b / denom;
            for (int g = 0; g < dstSize; g++) {
                const float fg = (float)g / denom;
                for (int r = 0; r < dstSize; r++) {
                    const float fr = (float)r / denom;
                    float oR = 0.0f, oG = 0.0f, oB = 0.0f;
                    EvalTetrahedralRgba(srcRgba, srcSize, fr, fg, fb, oR, oG, oB);
                    const size_t idx = (((size_t)b * (size_t)dstSize + (size_t)g) * (size_t)dstSize + (size_t)r) * 3u;
                    outRgb[idx + 0u] = oR;
                    outRgb[idx + 1u] = oG;
                    outRgb[idx + 2u] = oB;
                }
            }
        }
    }
    return true;
}

std::vector<float> GenerateNeutral3DLutRgba(int size) {
    if (size < 2 || size > 128) return {};
    std::vector<float> out((size_t)size * (size_t)size * (size_t)size * 4u);
    const float denom = (float)(size - 1);
    for (int b = 0; b < size; b++)
        for (int g = 0; g < size; g++)
            for (int r = 0; r < size; r++) {
                const size_t idx = (((size_t)b * (size_t)size + (size_t)g) * (size_t)size + (size_t)r) * 4u;
                out[idx + 0u] = (float)r / denom;
                out[idx + 1u] = (float)g / denom;
                out[idx + 2u] = (float)b / denom;
                out[idx + 3u] = 1.0f;
            }
    return out;
}

std::vector<float> GenerateSwapRG3DLutRgba(int size) {
    if (size < 2 || size > 128) return {};
    std::vector<float> out((size_t)size * (size_t)size * (size_t)size * 4u);
    const float denom = (float)(size - 1);
    for (int b = 0; b < size; b++)
        for (int g = 0; g < size; g++)
            for (int r = 0; r < size; r++) {
                const size_t idx = (((size_t)b * (size_t)size + (size_t)g) * (size_t)size + (size_t)r) * 4u;
                out[idx + 0u] = (float)g / denom;   // swap R <- G
                out[idx + 1u] = (float)r / denom;   // swap G <- R
                out[idx + 2u] = (float)b / denom;
                out[idx + 3u] = 1.0f;
            }
    return out;
}

void MarkHwLutSinkApplied() {
    g_hwLutAnyApplied.store(true, std::memory_order_release);
}

bool HasAnyHwLutSinkApplied() {
    return g_hwLutAnyApplied.load(std::memory_order_acquire);
}

bool ResetAllActiveHwLutSinks(bool forceProbe) {
    if (!forceProbe && !g_hwLutAnyApplied.load(std::memory_order_acquire))
        return true;

    bool allOk = true;
    // One error string per vendor, so a warning can only carry its own vendor's text (with a shared one, an IGCL
    // failure path that leaves the string as it found it printed ADLX's text under the Intel label).
    if (auto adlx = CreateAdlxHwLutSink()) {
        const auto pr = adlx->Probe();
        if (pr.available) {
            std::string adlxErr;
            if (!adlx->ResetAll(adlxErr)) {
                allOk = false;
                std::cerr << "[HwLut] AMD ADLX reset warning: " << adlxErr << std::endl;
            }
        }
    }
    if (auto igcl = CreateIgclHwLutSink()) {
        const auto pr = igcl->Probe();
        if (pr.available) {
            std::string igclErr;
            if (!igcl->ResetAll(igclErr)) {
                allOk = false;
                std::cerr << "[HwLut] Intel IGCL reset warning: " << igclErr << std::endl;
            }
        }
    }
    if (allOk) g_hwLutAnyApplied.store(false, std::memory_order_release);
    return allOk;
}
