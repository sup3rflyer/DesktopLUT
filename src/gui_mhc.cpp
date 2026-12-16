// DesktopLUT - gui_mhc.cpp
// MHC settings dialog and helpers

#include "fald.h"
#include "gui_mhc.h"
#include "gui.h"
#include "globals.h"
#include "settings.h"
#include "processing.h"
#include "color.h"
#include "mhc.h"
#include "mhc_fallback.h"
#include "displayconfig.h"
#include "dwm_inject.h"
#include <mutex>
#include <map>
#include <commctrl.h>
#include <commdlg.h>
#include "desktoplut_ipc_server.h"   // IsCalibrationOrLiveEditActive
#include "actions/notify.h"
#include "actions/actions.h"   // DecideNeutralProfilePeak
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <iostream>

// ============================================================================
// SECTION: MHC Helper Functions
// ============================================================================


// Update MHC active flags on the running MonitorContext
// Called after MHC install/remove/enable toggle — tracks state for diagnostics and live preview
void UpdateMhcFlagsLive(int monitorIndex) {
    // The profile on a display changed: one whose calibration the DWM hook applies follows (mhc_fallback.h).
    if (MhcFallbackEngaged()) RequestMhcFallback();

    // Snapshot MHC state under lock — callers may have just released the mutex
    bool sdrMhcActive, hdrMhcActive, sdrHasGs, hdrHasGs;
    bool sdrPrimEnabled, hdrPrimEnabled;
    {
        std::lock_guard<std::mutex> lock(g_monitorSettingsMutex);
        if (monitorIndex < 0 || monitorIndex >= (int)g_gui.monitorSettings.size()) return;
        const auto& ms = g_gui.monitorSettings[monitorIndex];

        sdrMhcActive = ms.sdrMHC.enabled && !ms.sdrMHC.profileName.empty();
        hdrMhcActive = ms.hdrMHC.enabled && !ms.hdrMHC.profileName.empty();
        // Grayscale flag covers all MHC gamma/grayscale forms that suppress shader equivalents
        sdrHasGs = MhcHasGrayscale(ms.sdrMHC, false);
        hdrHasGs = MhcHasGrayscale(ms.hdrMHC, true);
        sdrPrimEnabled = ms.sdrMHC.primariesEnabled;
        hdrPrimEnabled = ms.hdrMHC.primariesEnabled;
    }

    // Update running MonitorContext if processing is active. The flag fields are
    // read by the render thread; the g_monitorsMutex here guards the container
    // traversal against a concurrent build/teardown (the snapshot lock above is
    // already released, so there is no nesting with g_monitorSettingsMutex).
    bool found = false;
    bool changed = false;
    FaldTrace("UpdateMhcFlagsLive: acquiring g_monitorsMutex");
    {
        std::lock_guard<std::mutex> lk(g_monitorsMutex);
        FaldTrace("UpdateMhcFlagsLive: got g_monitorsMutex");
        for (auto& ctx : g_monitors) {
            if (ctx.index == monitorIndex) {
                const bool newSdrPrim = sdrMhcActive && sdrPrimEnabled;
                const bool newSdrGs = sdrMhcActive && sdrHasGs;
                const bool newHdrPrim = hdrMhcActive && hdrPrimEnabled;
                const bool newHdrGs = hdrMhcActive && hdrHasGs;
                changed = (ctx.sdrMhcPrimariesActive.exchange(newSdrPrim) != newSdrPrim) ||
                          (ctx.sdrMhcGrayscaleActive.exchange(newSdrGs) != newSdrGs) ||
                          (ctx.hdrMhcPrimariesActive.exchange(newHdrPrim) != newHdrPrim) ||
                          (ctx.hdrMhcGrayscaleActive.exchange(newHdrGs) != newHdrGs);
                if (changed) {
                    ctx.cbDirty = true;
                    ctx.redrawRequested.store(true);
                }
                std::cout << "[MHC Flags] mon=" << monitorIndex
                          << " sdrPrim=" << ctx.sdrMhcPrimariesActive
                          << " sdrGs=" << ctx.sdrMhcGrayscaleActive
                          << " hdrPrim=" << ctx.hdrMhcPrimariesActive
                          << " hdrGs=" << ctx.hdrMhcGrayscaleActive << std::endl;
                found = true;
                break;
            }
        }
        if (!found && !g_monitors.empty()) {
            std::cout << "[MHC Flags] mon=" << monitorIndex
                      << " NOT FOUND in g_monitors (size=" << g_monitors.size() << ")" << std::endl;
        }
    }
    if (changed && g_overlayWakeEvent) SetEvent(g_overlayWakeEvent);
}

bool MhcSdrGamma24(const MHCSettings& mhc) {
    return mhc.correctionGrayscale.use24Gamma || mhc.baseGrayscale.use24Gamma;
}

bool MhcHasGrayscale(const MHCSettings& mhc, bool isHDR) {
    return mhc.baseGrayscale.enabled || mhc.correctionGrayscale.enabled ||
           mhc.hasPerChannelTRC || !mhc.sourceFilePath.empty() ||
           (isHDR ? mhc.desktopGammaEnabled : MhcSdrGamma24(mhc));
}

// Compute metadata strings for display in MHC section labels
void ComputeMhcMetadata(MHCSettings& mhc, bool isHDR) {
    // --- Primaries label ---
    if (!mhc.primariesEnabled) {
        mhc.metaPrimaries = isHDR ? L"Rec.2020" : L"sRGB";
    } else if (mhc.primariesPreset == 0) {
        // Preset 0 = sRGB/Rec.709
        if (!isHDR && MhcSdrGamma24(mhc))
            mhc.metaPrimaries = L"Rec.709";
        else
            mhc.metaPrimaries = L"sRGB";
    } else if (mhc.primariesPreset < g_numPresetPrimaries - 1) {
        mhc.metaPrimaries = g_presetPrimaries[mhc.primariesPreset].name;
    } else {
        // Custom preset - try to match against known primaries for a nicer label
        const float tol = 0.005f;
        bool matched = false;
        for (int i = 0; i < g_numPresetPrimaries - 1; i++) {
            const auto& p = g_presetPrimaries[i];
            if (fabsf(mhc.customPrimaries.Rx - p.Rx) < tol && fabsf(mhc.customPrimaries.Ry - p.Ry) < tol &&
                fabsf(mhc.customPrimaries.Gx - p.Gx) < tol && fabsf(mhc.customPrimaries.Gy - p.Gy) < tol &&
                fabsf(mhc.customPrimaries.Bx - p.Bx) < tol && fabsf(mhc.customPrimaries.By - p.By) < tol) {
                mhc.metaPrimaries = p.name;
                // Refine sRGB vs Rec.709
                if (i == 0 && !isHDR && MhcSdrGamma24(mhc))
                    mhc.metaPrimaries = L"Rec.709";
                matched = true;
                break;
            }
        }
        if (!matched)
            mhc.metaPrimaries = L"Custom";
    }

    // --- Gamma/EOTF label ---
    // Check if grayscale points are manually adjusted from default
    // (only meaningful when per-channel TRC is NOT present, since TRC overrides grayscale in profile)
    bool hasAdjustedPoints = false;
    if (!mhc.hasPerChannelTRC && mhc.baseGrayscale.enabled && !mhc.baseGrayscale.points.empty()) {
        GrayscaleSettings defaultGs;
        defaultGs.pointCount = mhc.baseGrayscale.pointCount;
        if (isHDR) defaultGs.initLinearPQ();
        else defaultGs.initLinear();
        for (int i = 0; i < mhc.baseGrayscale.pointCount && i < (int)mhc.baseGrayscale.points.size(); i++) {
            if (i < (int)defaultGs.points.size() && fabsf(mhc.baseGrayscale.points[i] - defaultGs.points[i]) > 0.001f) {
                hasAdjustedPoints = true;
                break;
            }
        }
    }

    std::wstring gammaBase;
    if (isHDR) {
        if (hasAdjustedPoints) {
            wchar_t buf[32];
            swprintf_s(buf, L"%dpt-Custom", mhc.baseGrayscale.pointCount);
            gammaBase = buf;
        } else {
            gammaBase = L"PQ";
        }
    } else {
        if (hasAdjustedPoints) {
            wchar_t buf[32];
            swprintf_s(buf, L"Custom (%dpt)", mhc.baseGrayscale.pointCount);
            gammaBase = buf;
        } else if (MhcSdrGamma24(mhc)) {
            gammaBase = L"2.2\u21922.4";
        } else {
            gammaBase = L"2.2";
        }
    }
    if (mhc.hasPerChannelTRC) {
        gammaBase += L" + TRC";
    }

    // --- White balance label ---
    if (mhc.whiteBalanceEnabled) {
        float wx = mhc.whiteBalanceWx, wy = mhc.whiteBalanceWy;
        if (fabsf(wx - 0.3127f) < 0.001f && fabsf(wy - 0.3290f) < 0.001f) {
            mhc.metaWhiteBalance = L"D65";
        } else {
            wchar_t wbBuf[48];
            _swprintf_s_l(wbBuf, _countof(wbBuf), L"Custom (%.4f, %.4f)", GetCLocale(), wx, wy);
            mhc.metaWhiteBalance = wbBuf;
        }
    } else {
        mhc.metaWhiteBalance.clear();
    }

    // Append desktop gamma and correction grayscale to gamma label
    if (isHDR && mhc.desktopGammaEnabled) {
        gammaBase += L" + DG";
    }
    if (mhc.correctionGrayscale.enabled) {
        gammaBase += L" + Corr";
    }
    mhc.metaGamma = gammaBase;

    // --- Peak nits (HDR only) ---
    if (isHDR) {
        mhc.metaPeakNits = mhc.baseGrayscale.peakNits;
    } else {
        mhc.metaPeakNits = 0.0f;
    }
}

// ============================================================================
// SECTION: MHC Profile Generation & Installation
// ============================================================================

float MhcProfileMetadataPeakNits(const MHCSettings& mhc, bool isHDR) {
    (void)isHDR;  // SDR profiles pin 80 nits in the writer; the value is only consumed for HDR
    // A source file (ICC / 1D cube) or an enabled, populated base grayscale carries the user's
    // configured peak; otherwise the profile keeps the MHC2ProfileParams default.
    if (!mhc.sourceFilePath.empty()) return mhc.baseGrayscale.peakNits;
    if (mhc.baseGrayscale.enabled && !mhc.baseGrayscale.points.empty()) return mhc.baseGrayscale.peakNits;
    // No measured peak: what Windows reported for the display before the one step put a profile of ours on it, so a
    // neutral profile (and the identity one after it) changes nothing HDR apps are told. Else the params default.
    if (isHDR && mhc.panelPeakNits > 0.0f && std::isfinite(mhc.panelPeakNits)) return mhc.panelPeakNits;
    return MHC2ProfileParams().peakNits;
}

// The MATRIX inputs only (primaries + white-balance gains): no files read, cheap. Shared by
// BuildMHC2Params and the metadata label's white-move cost.
void BuildMHC2MatrixParams(const MHCSettings& mhc, bool isHDR, MHC2ProfileParams& params) {
    params.isHDR = isHDR;

    if (mhc.primariesEnabled) {
        params.primariesEnabled = true;
        int preset = mhc.primariesPreset;
        if (preset < 0 || preset >= g_numPresetPrimaries) preset = 0;
        if (preset == g_numPresetPrimaries - 1) {
            const auto& cp = mhc.customPrimaries;
            params.displayPrimaries = { cp.Rx, cp.Ry, cp.Gx, cp.Gy, cp.Bx, cp.By, cp.Wx, cp.Wy };
        } else {
            const auto& p = g_presetPrimaries[preset];
            params.displayPrimaries = { p.Rx, p.Ry, p.Gx, p.Gy, p.Bx, p.By, p.Wx, p.Wy };
        }
    }

    // White balance gains (von Kries), solved in the basis the matrix scales: the generator's SOURCE
    // primaries (MhcSourcePrimaries — sRGB for SDR, the panel's native primaries for HDR with
    // primaries, BT.2020 otherwise). Needs params.isHDR / primaries set above.
    if (mhc.whiteBalanceEnabled) {
        float wx = mhc.whiteBalanceWx, wy = mhc.whiteBalanceWy;
        // Check if not D65 (within tolerance)
        bool isD65 = (fabsf(wx - 0.3127f) < 0.001f && fabsf(wy - 0.3290f) < 0.001f);
        if (!isD65 && wy > 0.001f) {
            MhcWhiteBalanceGains(MhcSourcePrimaries(params), wx, wy, params.whiteBalanceGains);
        }
    }
}

// The imported source files, read once per version: a live edit recomputes the profile on every change, and
// re-parsing a 4096-entry cube each time is waste. A version is the file's identity (volume + file index: a replaced
// file is another file) + size + last write + change time (NTFS: any write or rename, whatever the last-write time
// says). Only successful reads are kept: a transient failure (a sharing lock, an offline placeholder) is retried on
// the next call. Any thread (BuildMHC2Params runs on the GUI, whitelist and processing threads).
namespace {
struct SourceFileStamp {
    uint32_t volume = 0;
    uint64_t index = 0;
    uint64_t size = 0;
    uint64_t written = 0;
    int64_t changed = 0;
    bool operator==(const SourceFileStamp& o) const {
        return volume == o.volume && index == o.index && size == o.size && written == o.written && changed == o.changed;
    }
};
bool StampOf(const std::wstring& path, SourceFileStamp& out) {
    HANDLE h = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    BY_HANDLE_FILE_INFORMATION fi;
    const bool ok = GetFileInformationByHandle(h, &fi) != FALSE;
    FILE_BASIC_INFO basic = {};
    const bool haveBasic = GetFileInformationByHandleEx(h, FileBasicInfo, &basic, sizeof(basic)) != FALSE;
    CloseHandle(h);
    if (!ok) return false;
    out.volume = fi.dwVolumeSerialNumber;
    out.index = ((uint64_t)fi.nFileIndexHigh << 32) | fi.nFileIndexLow;
    out.size = ((uint64_t)fi.nFileSizeHigh << 32) | fi.nFileSizeLow;
    out.written = ((uint64_t)fi.ftLastWriteTime.dwHighDateTime << 32) | fi.ftLastWriteTime.dwLowDateTime;
    out.changed = haveBasic ? basic.ChangeTime.QuadPart : 0;
    return true;
}
struct CachedCube { SourceFileStamp stamp; std::vector<float> r, g, b; };
struct CachedIcc { SourceFileStamp stamp; ICCProfileData icc; };
std::mutex g_sourceCacheMutex;
std::map<std::wstring, CachedCube> g_cubeCache;
std::map<std::wstring, CachedIcc> g_iccCache;
}  // namespace

bool LoadSourceCube(const std::wstring& path, std::vector<float>& r, std::vector<float>& g, std::vector<float>& b) {
    SourceFileStamp stamp;
    if (!StampOf(path, stamp)) return false;
    {
        std::lock_guard<std::mutex> lk(g_sourceCacheMutex);
        auto it = g_cubeCache.find(path);
        if (it != g_cubeCache.end() && it->second.stamp == stamp) {
            r = it->second.r; g = it->second.g; b = it->second.b;
            return true;
        }
    }
    CachedCube c;
    c.stamp = stamp;
    std::lock_guard<std::mutex> lk(g_sourceCacheMutex);
    if (!Load1DCubeLUT(path, c.r, c.g, c.b)) {
        g_cubeCache.erase(path);
        return false;
    }
    r = c.r; g = c.g; b = c.b;
    g_cubeCache[path] = std::move(c);
    return true;
}

bool LoadSourceIcc(const std::wstring& path, ICCProfileData& icc) {
    SourceFileStamp stamp;
    if (!StampOf(path, stamp)) return false;
    {
        std::lock_guard<std::mutex> lk(g_sourceCacheMutex);
        auto it = g_iccCache.find(path);
        if (it != g_iccCache.end() && it->second.stamp == stamp) {
            icc = it->second.icc;
            return true;
        }
    }
    CachedIcc c;
    c.stamp = stamp;
    std::lock_guard<std::mutex> lk(g_sourceCacheMutex);
    if (!ReadICCProfile(path, c.icc)) {
        g_iccCache.erase(path);
        return false;
    }
    icc = c.icc;
    g_iccCache[path] = std::move(c);
    return true;
}

// Build MHC2ProfileParams from current MHCSettings (shared by Generate and Regenerate). False when the
// imported source file (1D cube / SDR ICC TRC) is set but cannot be read: the params then lack the
// correction, and a profile generated from them would silently install an identity curve (T1.16) —
// every caller keeps the installed profile instead.
bool BuildMHC2Params(const MHCSettings& mhc, bool isHDR, int monitorIndex, MHC2ProfileParams& params) {
    {
        std::lock_guard<std::mutex> lock(g_monitorSettingsMutex);
        params.monitorName = (monitorIndex >= 0 && monitorIndex < (int)g_gui.monitorNames.size())
            ? g_gui.monitorNames[monitorIndex] : L"Monitor";
    }
    BuildMHC2MatrixParams(mhc, isHDR, params);

    // Luminance metadata (lumi tag / MHC2 MaxCLL + HDR curve scaling) — one source of truth shared
    // with the identity profile (MhcProfileMetadataPeakNits mirrors the branches below exactly).
    params.peakNits = MhcProfileMetadataPeakNits(mhc, isHDR);

    // If source file is set, re-read and use per-channel data directly
    if (!mhc.sourceFilePath.empty()) {
        if (mhc.sourceIs1DCube) {
            // 1D cube: per-channel correction curves used directly as MHC2 LUT
            std::vector<float> corrR, corrG, corrB;
            if (!LoadSourceCube(mhc.sourceFilePath, corrR, corrG, corrB)) {
                std::wcerr << L"[MHC] the imported 1D cube cannot be read: " << mhc.sourceFilePath << std::endl;
                return false;
            }
            {
                params.hasPrecomputedCorrection = true;
                params.corrR = std::move(corrR);
                params.corrG = std::move(corrG);
                params.corrB = std::move(corrB);
                params.grayscaleEnabled = true;
                params.grayscale.enabled = true;
            }
        } else if (!isHDR) {
            // SDR ICC profile: use per-channel TRC for correction (shape reliable per research)
            // TRC inverted against target gamma (2.2/2.4)
            // HDR ICC TRC disabled: DisplayCal's sparse measurements + curve fitting produce
            // shadow corrections 10-20x too aggressive vs ColourSpace ground truth
            ICCProfileData icc;
            if (!LoadSourceIcc(mhc.sourceFilePath, icc) || !icc.hasTRC) {
                std::wcerr << L"[MHC] the imported ICC profile cannot be read (or lost its TRC): "
                           << mhc.sourceFilePath << std::endl;
                return false;
            }
            {
                params.hasPerChannelTRC = true;
                params.trcR = icc.trcR;
                params.trcG = icc.trcG;
                params.trcB = icc.trcB;
                params.grayscaleEnabled = true;
                params.grayscale.enabled = true;
                params.grayscale.use24Gamma = mhc.baseGrayscale.use24Gamma;
            }
        }
        // Peak nits is display metadata, needed regardless of file type (set above via
        // MhcProfileMetadataPeakNits = baseGrayscale.peakNits on this branch).
    } else {
        // params.peakNits = baseGrayscale.peakNits when enabled (set above via MhcProfileMetadataPeakNits)
        SetMhcBaseParams(mhc.baseGrayscale, params);
    }

    // Desktop gamma (HDR only): sRGB→2.2 baked into 1D LUT, referenced to the display's SDR white level
    if (isHDR && mhc.desktopGammaEnabled) {
        params.desktopGammaEnabled = true;
        params.sdrWhiteNits = IsValidSdrWhiteNits(mhc.dgSdrWhiteNits) ? mhc.dgSdrWhiteNits : 80.0f;
    }

    // Correction grayscale (fine-tuning on top of base)
    SetMhcCorrectionParams(mhc.correctionGrayscale, params);

    // SDR GAMMA 2.4, ahead of the whole calibration (base + fine-tune) — with or without a fine-tune curve. (The
    // grayscale.use24Gamma set above is the base flag alone: it keeps choosing the profile's TRC tag.)
    params.sdrGamma24 = !isHDR && MhcSdrGamma24(mhc);
    return true;
}

void SetMhcBaseParams(const GrayscaleSettings& base, MHC2ProfileParams& params) {
    if (!base.enabled) return;
    // Safety: if points are empty (e.g., dialog set enabled=true without init), use identity
    if (base.points.empty()) {
        params.grayscaleEnabled = false;
        params.grayscale.enabled = false;
        return;
    }
    params.grayscaleEnabled = true;
    params.grayscale.enabled = true;
    params.grayscale.pointCount = base.pointCount;
    for (int i = 0; i < base.pointCount && i < 32; i++) {
        params.grayscale.points[i] = (i < (int)base.points.size()) ? base.points[i] : 0.0f;
        // Compute per-channel values from base * deviation
        float b = params.grayscale.points[i];
        float devR = (i < (int)base.rgbDeviations[0].size()) ? base.rgbDeviations[0][i] : 1.0f;
        float devG = (i < (int)base.rgbDeviations[1].size()) ? base.rgbDeviations[1][i] : 1.0f;
        float devB = (i < (int)base.rgbDeviations[2].size()) ? base.rgbDeviations[2][i] : 1.0f;
        params.grayscale.pointsR[i] = b * devR;
        params.grayscale.pointsG[i] = b * devG;
        params.grayscale.pointsB[i] = b * devB;
    }
    params.grayscale.use24Gamma = base.use24Gamma;
    params.grayscale.peakNits = base.peakNits;
}

void SetMhcCorrectionParams(const GrayscaleSettings& gs, MHC2ProfileParams& params) {
    if (!gs.enabled || gs.points.empty()) return;
    params.correctionGrayscaleEnabled = true;
    params.correctionGrayscale.enabled = true;
    params.correctionGrayscale.pointCount = gs.pointCount;
    for (int i = 0; i < gs.pointCount && i < 32; i++) {
        params.correctionGrayscale.points[i] = (i < (int)gs.points.size()) ? gs.points[i] : 0.0f;
        float base = params.correctionGrayscale.points[i];
        float devR = (i < (int)gs.rgbDeviations[0].size()) ? gs.rgbDeviations[0][i] : 1.0f;
        float devG = (i < (int)gs.rgbDeviations[1].size()) ? gs.rgbDeviations[1][i] : 1.0f;
        float devB = (i < (int)gs.rgbDeviations[2].size()) ? gs.rgbDeviations[2][i] : 1.0f;
        params.correctionGrayscale.pointsR[i] = base * devR;
        params.correctionGrayscale.pointsG[i] = base * devG;
        params.correctionGrayscale.pointsB[i] = base * devB;
    }
    // (The curve's use24Gamma is the GAMMA 2.4 switch: params.sdrGamma24, set by BuildMHC2Params — not a part of it.)
    params.correctionGrayscale.peakNits = gs.peakNits;
}

// ============================================================================
// SECTION: Permutation Profile System
// ============================================================================

uint8_t NormalizeMhcPerm(uint8_t perm) {
    perm &= (uint8_t)(MHCSettings::PERM_COUNT - 1);
    if (perm & MHCSettings::PERM_NOPRIM) perm &= (uint8_t)~MHCSettings::PERM_WB;
    if (perm & MHCSettings::PERM_NOGRAY) perm &= (uint8_t)~(MHCSettings::PERM_DG | MHCSettings::PERM_GS);
    return perm;
}

bool MhcBakesRefreshTrim(const MHCSettings& mhc, bool isHDR, uint8_t perm) {
    return isHDR && !(NormalizeMhcPerm(perm) & MHCSettings::PERM_NOGRAY) && mhc.refreshTrimEnabled &&
           mhc.refreshTrimWant.active && !mhc.refreshTrimWant.stamp.empty();
}

std::string MhcExpectedTrimStamp(const MHCSettings& mhc, bool isHDR, uint8_t perm) {
    return MhcBakesRefreshTrim(mhc, isHDR, perm) ? mhc.refreshTrimWant.stamp : std::string();
}

bool MhcPermTrimBakedAt(const MHCSettings& mhc, bool isHDR, int perm) {
    if (perm < 0 || perm >= MHCSettings::PERM_COUNT) return true;
    return mhc.permTrimStamp[perm] == MhcExpectedTrimStamp(mhc, isHDR, (uint8_t)perm);
}

// Build MHC2ProfileParams for a specific permutation bitmask.
// Starts from the full MHCSettings, then disables corrections not in the bitmask. A bypassed stage gets
// exactly the identity profile's fields (BuildIdentityMHC2Params) while the luminance metadata stays what
// the full profile carries, so a stage switch never changes the peak Windows reports to HDR apps.
// The display's max full-frame luminance as its EDID declares it (CTA-861.3 max frame-average; 0 = not declared or
// unreadable). An EDID does not change under a device path, so the registry read happens once per display (live HDR
// edit previews rebuild these params on every slider move); a failed read is not remembered (tried again next time).
static float MhcEdidFullFrameNits(int monitorIndex) {
    DisplayInfo di;
    if (monitorIndex < 0 || !GetDisplayInfoForMonitor(monitorIndex, di) || di.devicePath.empty()) return 0.0f;
    static std::mutex cacheMutex;
    static std::map<std::wstring, float> cache;
    {
        std::lock_guard<std::mutex> lock(cacheMutex);
        auto it = cache.find(di.devicePath);
        if (it != cache.end()) return it->second;
    }
    std::vector<BYTE> edid;
    if (!ReadEDIDForDisplay(di, edid)) return 0.0f;
    EdidHdrLuminance lum;
    const float nits = ParseEDIDHdrLuminance(edid.data(), edid.size(), lum) ? lum.maxFrameAvgNits : 0.0f;
    std::lock_guard<std::mutex> lock(cacheMutex);
    cache[di.devicePath] = nits;
    return nits;
}

bool BuildMHC2ParamsForPerm(const MHCSettings& mhc, bool isHDR, int monitorIndex,
                            uint8_t perm, MHC2ProfileParams& params) {
    perm = NormalizeMhcPerm(perm);
    if (perm & MHCSettings::PERM_NOGRAY) {
        // The grayscale stage's inputs are not needed (an unreadable imported file must not block it).
        MHCSettings m = mhc;
        m.sourceFilePath.clear();
        m.sourceIs1DCube = false;
        m.hasPerChannelTRC = false;
        m.baseGrayscale.enabled = false;
        m.correctionGrayscale.enabled = false;
        m.desktopGammaEnabled = false;
        if (!BuildMHC2Params(m, isHDR, monitorIndex, params)) return false;
        params.peakNits = MhcProfileMetadataPeakNits(mhc, isHDR);
        params.grayscaleEnabled = false;
        params.grayscale.enabled = false;
        params.grayscale.use24Gamma = false;
        params.sdrGamma24 = false;            // GAMMA 2.4 belongs to the grayscale stage
        params.hasPerChannelTRC = false;
        params.hasPrecomputedCorrection = false;
        params.desktopGammaEnabled = false;
        params.correctionGrayscaleEnabled = false;
        params.correctionGrayscale.enabled = false;
    } else if (!BuildMHC2Params(mhc, isHDR, monitorIndex, params)) {
        return false;
    }
    if (perm & MHCSettings::PERM_NOPRIM) {
        params.primariesEnabled = false;   // display := src => identity matrix
        params.whiteBalanceGains[0] = params.whiteBalanceGains[1] = params.whiteBalanceGains[2] = 1.0f;
    }

    // Disable white balance if PERM_WB bit is not set
    if (!(perm & MHCSettings::PERM_WB)) {
        params.whiteBalanceGains[0] = 1.0f;
        params.whiteBalanceGains[1] = 1.0f;
        params.whiteBalanceGains[2] = 1.0f;
    }

    // Desktop gamma follows PERM_DG strictly (HDR only, not grayscale-bypassed): prevents
    // baking a non-DG profile into a PERM_DG cache slot and permanently poisoning it.
    if (!(perm & MHCSettings::PERM_DG) || !isHDR || (perm & MHCSettings::PERM_NOGRAY)) {
        params.desktopGammaEnabled = false;
    } else {
        params.desktopGammaEnabled = true;
        params.sdrWhiteNits = IsValidSdrWhiteNits(mhc.dgSdrWhiteNits) ? mhc.dgSdrWhiteNits : 80.0f;
    }

    // Disable correction grayscale if PERM_GS bit is not set
    if (!(perm & MHCSettings::PERM_GS)) {
        params.correctionGrayscaleEnabled = false;
        params.correctionGrayscale.enabled = false;
    }

    // The Windows tone map bypass: only the luminance tags say 10000 nits; every curve stays scaled to the panel.
    params.reportedPeakNits = (isHDR && (perm & MHCSettings::PERM_PEAK_MAX)) ? kWindowsToneMapBypassNits : 0.0f;
    // The lumi tag's max full-frame luminance (Windows reads lumi as MaxFullFrameLuminance; it used to carry the peak):
    // the EDID's frame-average where the display declares one (MhcLumiNits; the bypass above keeps 10000).
    params.fullFrameNits = isHDR ? MhcEdidFullFrameNits(monitorIndex) : 0.0f;

    // The refresh-rate trim the display's live rate asks for (HDR). Part of the grayscale stage: the stage bypass
    // leaves it out, like desktop gamma (bypassed means nobody does it).
    params.refreshTrim = MhcBakesRefreshTrim(mhc, isHDR, perm) ? mhc.refreshTrimWant : MhcRefreshTrim{};
    return true;
}

// DWM applies SDR gamma 2.2 itself on display `monitorIndex` (-1 = no particular display), so no HDR variant with
// desktop gamma belongs on its scanout: BoostSDRLuminance is spliced in this dwm.exe, or the live switch is handing
// over (Cp4HoldsMhcDesktopGamma: from before the flag is published until the splice is confirmed gone). Except under
// the mixed HDR + ACM SDR guard, for an HDR display whose Windows SDR white level is <= 81 nits: the DLL's guarded
// template (2.2 only where SDRBoost > 1.001) leaves that display stock, and its MHC desktop gamma is the only gamma
// it gets.
// The user's pause of the per-surface switch (the desktop gamma hotkey / the title switch while DWM HOOK + SDR GAMMA
// 2.2 are on: g_sdrGammaHotkeyPaused) is part of the plan itself: paused means stock sRGB on every display, so no
// variant with desktop gamma belongs anywhere — the guard's keep mask included (that display is paused too). The pause
// used to be expressed by clearing g_userDesktopGammaMode, which every later reader of that flag (a display change's
// settings re-attach, the whitelist, a new bake) could undo or misread.
static bool SdrGammaUserPaused() {
    return g_sdrGammaHotkeyPaused.load(std::memory_order_acquire) && g_dwmHookMode.load() && g_dwmHookSdrGamma22.load();
}

static bool SdrGammaKeepsMhcDgOut(int monitorIndex) {
    if (SdrGammaUserPaused()) return true;
    if (!IsDwmSdrGammaSplicedForCurrentDwm() && !Cp4HoldsMhcDesktopGamma()) return false;
    if (monitorIndex >= 0 && monitorIndex < 32 && ((Cp4AcmGuardKeepDgMask() >> monitorIndex) & 1u)) return false;
    return true;
}

uint8_t ComputeMhcPermutation(const MHCSettings& mhc, bool isHDR, int monitorIndex) {
    uint8_t perm = 0;

    // WB: enabled AND not D65 (within tolerance) AND meaningful gains
    if (mhc.whiteBalanceEnabled) {
        bool isD65 = (fabsf(mhc.whiteBalanceWx - 0.3127f) < 0.001f &&
                      fabsf(mhc.whiteBalanceWy - 0.3290f) < 0.001f);
        if (!isD65 && mhc.whiteBalanceWy > 0.001f)
            perm |= MHCSettings::PERM_WB;
    }

    // DG: HDR only — suppressed when the current dwm.exe PID has spliced BoostSDRLuminance (double-gamma interlock),
    // or the live switch holds it out (SdrGammaKeepsMhcDgOut). Callers that know the display index pass it directly
    // (L1: avoids unlocked monitorSettings traversal and keeps mhcCopy bakes ACM-guard aware).
    if (isHDR && mhc.desktopGammaEnabled && !mhc.dgHotkeyOff) {
        if (!SdrGammaKeepsMhcDgOut(monitorIndex)) perm |= MHCSettings::PERM_DG;
    }

    // GS: correction grayscale with actual data
    if (mhc.correctionGrayscale.enabled && !mhc.correctionGrayscale.points.empty())
        perm |= MHCSettings::PERM_GS;

    // Stage bypasses (the interface's switches) override the stage's own bits.
    if (mhc.bypassPrimaries) perm |= MHCSettings::PERM_NOPRIM;
    if (mhc.bypassGrayscale) perm |= MHCSettings::PERM_NOGRAY;

    // What Windows is told the peak is (the Windows tone map, resolved at runtime): HDR only.
    if (isHDR && mhc.reportPeakMax) perm |= MHCSettings::PERM_PEAK_MAX;
    return NormalizeMhcPerm(perm);
}

// Delete all cached permutation profiles from disk (except the active one if keepActive=true, and except any file
// needed as hardware evidence for a foreign-store display — mhc_fallback.h).
static void ClearPermCache(MHCSettings& mhc, int /*monitorIndex*/, bool /*isHDR*/, bool keepActive) {
    wchar_t sysDir[MAX_PATH];
    GetSystemDirectory(sysDir, MAX_PATH);
    std::wstring colorDir = std::wstring(sysDir) + L"\\spool\\drivers\\color\\";
    std::set<std::wstring> keep;
    CollectMhcFallbackKeepNames(keep);
    auto isKept = [&](const std::wstring& name) {
        if (keep.empty()) return false;
        std::wstring lo = name;
        for (auto& c : lo) c = (wchar_t)std::towlower(c);
        return keep.count(lo) != 0;
    };

    for (int k = 0; k < MHCSettings::PERM_COUNT; k++) {
        if (keepActive && k == (int)mhc.activePerm) continue;
        if (!mhc.permNames[k].empty()) {
            if (!isKept(mhc.permNames[k]))
                DeleteFileW((colorDir + mhc.permNames[k]).c_str());
            mhc.permNames[k].clear();
            mhc.permPaths[k].clear();
        }
        mhc.permTrimStamp[k].clear();
    }
    // The variants kept for other refresh trims were baked from the same (now changed) data.
    for (const auto& e : mhc.trimStash)
        if (e.name != mhc.profileName && !isKept(e.name)) DeleteFileW((colorDir + e.name).c_str());
    mhc.trimStash.clear();
}

// The refresh trim a bake carries: its stamp, "" = none (HDR only).
static std::string TrimBakeStamp(const MHC2ProfileParams& params) {
    return (params.isHDR && params.refreshTrim.active) ? params.refreshTrim.stamp : std::string();
}

// "_R47952" for a profile baked with the 47.952-Hz trim (the rate in mHz), "" without one: what a file name carries.
static std::wstring TrimNameTag(const MHC2ProfileParams& params) {
    if (!params.isHDR || !params.refreshTrim.active || !(params.refreshTrim.rateHz > 0.0)) return {};
    return L"_R" + std::to_wstring((long long)std::llround(params.refreshTrim.rateHz * 1000.0));
}

constexpr size_t kMhcTrimStashMax = 16;   // a few rates x the permutations a session swaps between

void StashMhcPermSlotLocked(MHCSettings& mhc, uint8_t perm) {
    if (perm >= MHCSettings::PERM_COUNT || mhc.permNames[perm].empty()) return;
    if (MhcPermDgBakedAt(mhc, perm, mhc.dgSdrWhiteNits)) {
        MHCSettings::TrimStashEntry e;
        e.perm = perm;
        e.trimStamp = mhc.permTrimStamp[perm];
        e.dgWhiteNits = mhc.permDgWhiteNits[perm];
        e.name = mhc.permNames[perm];
        e.path = mhc.permPaths[perm];
        mhc.trimStash.erase(std::remove_if(mhc.trimStash.begin(), mhc.trimStash.end(),
                                           [&](const MHCSettings::TrimStashEntry& x) {
                                               return x.perm == e.perm && x.trimStamp == e.trimStamp;
                                           }),
                            mhc.trimStash.end());
        mhc.trimStash.push_back(std::move(e));
        while (mhc.trimStash.size() > kMhcTrimStashMax) {
            auto victim = std::find_if(mhc.trimStash.begin(), mhc.trimStash.end(),
                                       [&](const MHCSettings::TrimStashEntry& x) { return x.name != mhc.profileName; });
            if (victim == mhc.trimStash.end()) break;
            mhc.trimStash.erase(victim);
        }
    }
    mhc.permNames[perm].clear();
    mhc.permPaths[perm].clear();
    mhc.permTrimStamp[perm].clear();
}

bool TakeStashedMhcVariantLocked(MHCSettings& mhc, bool isHDR, uint8_t perm, bool checkFile) {
    const std::string want = MhcExpectedTrimStamp(mhc, isHDR, perm);
    for (size_t i = 0; i < mhc.trimStash.size(); i++) {
        const MHCSettings::TrimStashEntry& e = mhc.trimStash[i];
        if (e.perm != perm || e.trimStamp != want) continue;
        const bool dgOk = !(perm & MHCSettings::PERM_DG) || e.dgWhiteNits == 0.0f ||
                          SameSdrWhiteNits(e.dgWhiteNits, mhc.dgSdrWhiteNits);
        if (!dgOk || (checkFile && GetFileAttributesW(e.path.c_str()) == INVALID_FILE_ATTRIBUTES)) {
            mhc.trimStash.erase(mhc.trimStash.begin() + (ptrdiff_t)i);   // unusable: forgotten
            return false;
        }
        MHCSettings::TrimStashEntry take = e;
        mhc.trimStash.erase(mhc.trimStash.begin() + (ptrdiff_t)i);
        StashMhcPermSlotLocked(mhc, perm);
        mhc.permNames[perm] = take.name;
        mhc.permPaths[perm] = take.path;
        mhc.permDgWhiteNits[perm] = take.dgWhiteNits;
        mhc.permTrimStamp[perm] = take.trimStamp;
        return true;
    }
    return false;
}

// The SDR white level a bake's desktop gamma used: 0 when the bake carries no DG (W-independent).
static float DgBakeStamp(const MHC2ProfileParams& params) {
    return (params.isHDR && params.desktopGammaEnabled) ? params.sdrWhiteNits : 0.0f;
}

bool MhcPermDgBakedAt(const MHCSettings& m, int perm, float sdrWhiteNits) {
    if (perm < 0 || perm >= MHCSettings::PERM_COUNT || !(perm & MHCSettings::PERM_DG)) return true;
    const float baked = m.permDgWhiteNits[perm];
    return baked == 0.0f || SameSdrWhiteNits(baked, sdrWhiteNits);
}

// Monotonic suffix appended to GetTickCount64() so two installs within the same 15.6 ms tick
// never generate identical .icm filenames (which caused DeleteFileW(oldPath) to delete the new file).
static std::wstring NextMhcUniqueStamp() {
    static std::atomic<uint64_t> s_seq{ 0 };
    const uint64_t seq = s_seq.fetch_add(1, std::memory_order_relaxed) + 1;
    return std::to_wstring(GetTickCount64()) + L"_" + std::to_wstring(seq);
}

bool EnsureMhcPermProfile(int monitorIndex, bool isHDR, uint8_t perm) {
    if (!IsMHC2ApiAvailable()) return false;
    perm = NormalizeMhcPerm(perm);

    // Check cache — fast path under lock. A DG variant baked under another SDR white level than the recorded
    // one (it raced a level change, or predates it) is regenerated rather than swapped in.
    {
        std::lock_guard<std::mutex> lock(g_monitorSettingsMutex);
        if (monitorIndex < 0 || monitorIndex >= (int)g_gui.monitorSettings.size()) return false;
        auto& mhc = isHDR ? g_gui.monitorSettings[monitorIndex].hdrMHC
                           : g_gui.monitorSettings[monitorIndex].sdrMHC;
        const bool dgCurrent = !mhc.permNames[perm].empty() && MhcPermDgBakedAt(mhc, perm, mhc.dgSdrWhiteNits);
        if (dgCurrent && MhcPermTrimBakedAt(mhc, isHDR, perm)) {
            // Verify file still exists on disk
            if (GetFileAttributesW(mhc.permPaths[perm].c_str()) != INVALID_FILE_ATTRIBUTES)
                return true;
            // File missing — fall through to generate
        } else if (TakeStashedMhcVariantLocked(mhc, isHDR, perm, true)) {
            // Baked for another refresh trim (or none): the variant for the trim wanted now was kept from an earlier
            // switch — a swap, no bake.
            std::cout << "MHC perm: P" << (int)perm << " for monitor " << monitorIndex
                      << " from the refresh-trim stash" << std::endl;
            return true;
        }
    }

    // Snapshot settings for generation (release lock during I/O)
    MHCSettings mhcCopy;
    {
        std::lock_guard<std::mutex> lock(g_monitorSettingsMutex);
        if (monitorIndex < 0 || monitorIndex >= (int)g_gui.monitorSettings.size()) return false;
        const auto& mhc = isHDR ? g_gui.monitorSettings[monitorIndex].hdrMHC
                                 : g_gui.monitorSettings[monitorIndex].sdrMHC;
        mhcCopy = mhc;
    }

    // Build params for the specific permutation
    MHC2ProfileParams params;
    if (!BuildMHC2ParamsForPerm(mhcCopy, isHDR, monitorIndex, perm, params)) return false;   // keep the current one

    std::vector<uint8_t> profileData;
    if (!GenerateMHC2Profile(params, profileData)) return false;

    DisplayInfo displayInfo;
    if (!GetDisplayInfoForMonitor(monitorIndex, displayInfo)) return false;

    // Unique filename encoding the permutation
    wchar_t monTag[8];
    swprintf_s(monTag, L"Mon%d", monitorIndex);
    std::wstring profileName = L"DesktopLUT_" + std::wstring(monTag)
        + L"_" + (isHDR ? L"HDR" : L"SDR") + L"_P" + std::to_wstring(perm) + TrimNameTag(params)
        + L"_" + NextMhcUniqueStamp() + L".icm";

    wchar_t tempDir[MAX_PATH];
    GetTempPathW(MAX_PATH, tempDir);
    std::wstring tempPath = std::wstring(tempDir) + profileName;

    if (!WriteMHC2Profile(profileData, tempPath)) return false;

    // Into the system color dir only, associated with nothing: the swap associates it. (It used to be installed AS
    // the default, removed, and the active profile re-associated — three visible profile switches on the display
    // before the swap itself, the first time a variant was needed.)
    if (!InstallMHC2ProfileFile(tempPath)) {
        DeleteFileW(tempPath.c_str());
        return false;
    }
    DeleteFileW(tempPath.c_str());

    wchar_t sysDir[MAX_PATH];
    GetSystemDirectory(sysDir, MAX_PATH);
    std::wstring profilePath = std::wstring(sysDir) + L"\\spool\\drivers\\color\\" + profileName;

    // Store in cache, stamped with the SDR white its DG was baked at (the snapshot's): if the recorded level
    // moved meanwhile, the stamp keeps the entry recognisably stale instead of silently passing for current.
    {
        std::lock_guard<std::mutex> lock(g_monitorSettingsMutex);
        if (monitorIndex < 0 || monitorIndex >= (int)g_gui.monitorSettings.size()) return false;
        auto& mhc = isHDR ? g_gui.monitorSettings[monitorIndex].hdrMHC
                           : g_gui.monitorSettings[monitorIndex].sdrMHC;
        // The slot's variant for another refresh trim is kept (a switch back swaps it in, no bake).
        if (!mhc.permNames[perm].empty() && mhc.permTrimStamp[perm] != TrimBakeStamp(params))
            StashMhcPermSlotLocked(mhc, perm);
        mhc.permNames[perm] = profileName;
        mhc.permPaths[perm] = profilePath;
        mhc.permDgWhiteNits[perm] = DgBakeStamp(params);
        mhc.permTrimStamp[perm] = TrimBakeStamp(params);
    }

    std::cout << "MHC perm: generated P" << (int)perm << " for monitor " << monitorIndex
              << (isHDR ? " HDR" : " SDR") << std::endl;
    return true;
}

// One permutation swap at a time: the GUI, whitelist and render threads swap (desktop gamma, the Windows tone map, the
// stage switches). SwapMhcPermBits reads the variant it changes inside it, so two swaps of different bits never undo
// each other (a reconcile computing its bits from a stale copy dropped the whitelist's desktop gamma change).
static std::mutex g_mhcSwapMutex;

static bool SwapMhcToPermutationLocked(int monitorIndex, bool isHDR, uint8_t newPerm) {
    // Callers flip single bits on the active permutation; a bypassed stage keeps its bits clear.
    newPerm = NormalizeMhcPerm(newPerm);
    // Double-gamma interlock, in the one place every swap passes (SwapMhcPermBits, SwapDgAll, MhcSetDesktopGamma,
    // RetryDgSwap, the whitelist, the Windows tone map's bit): while this dwm.exe has BoostSDRLuminance spliced, SDR
    // content already gets gamma 2.2 inside DWM, so no HDR variant with desktop gamma baked in may go on scanout.
    // The swap lands on the same variant without the bit (the setting itself, desktopGammaEnabled, is untouched:
    // ReconcileMhcDesktopGammaPerm puts the bit back when the splice is gone).
    // The user's pause of the per-surface switch keeps it out the same way (stock sRGB everywhere until resumed).
    if (isHDR && (newPerm & MHCSettings::PERM_DG) != 0 && SdrGammaKeepsMhcDgOut(monitorIndex)) {
        newPerm = NormalizeMhcPerm(static_cast<uint8_t>(newPerm & ~MHCSettings::PERM_DG));
        std::cout << "MHC perm: desktop gamma left out for monitor " << monitorIndex
                  << (SdrGammaUserPaused()
                          ? " (per-surface SDR gamma 2.2 is paused by the user: stock sRGB until resumed)"
                          : " (DWM applies SDR gamma 2.2 itself: BoostSDRLuminance is spliced or being switched on)")
                  << std::endl;
    }
    // Ensure the target variant exists
    if (!EnsureMhcPermProfile(monitorIndex, isHDR, newPerm)) return false;

    // Re-check after EnsureMhcPermProfile: baking a missing variant can take tens of milliseconds, during which
    // CP4 Arming/Engaging (or user pause) may have engaged the double-gamma hold.
    if (isHDR && (newPerm & MHCSettings::PERM_DG) != 0 && SdrGammaKeepsMhcDgOut(monitorIndex)) {
        newPerm = NormalizeMhcPerm(static_cast<uint8_t>(newPerm & ~MHCSettings::PERM_DG));
        std::cout << "MHC perm: desktop gamma left out for monitor " << monitorIndex
                  << " (interlock engaged during variant bake)" << std::endl;
        if (!EnsureMhcPermProfile(monitorIndex, isHDR, newPerm)) return false;
    }

    DisplayInfo displayInfo;
    if (!GetDisplayInfoForMonitor(monitorIndex, displayInfo)) return false;

    std::wstring oldName, newName, newPath;
    {
        std::lock_guard<std::mutex> lock(g_monitorSettingsMutex);
        if (monitorIndex < 0 || monitorIndex >= (int)g_gui.monitorSettings.size()) return false;
        auto& mhc = isHDR ? g_gui.monitorSettings[monitorIndex].hdrMHC
                           : g_gui.monitorSettings[monitorIndex].sdrMHC;
        // Already active — unless the slot holds another variant than the one on screen now (EnsureMhcPermProfile
        // just put the one for the refresh trim wanted now there): then that one goes on.
        if (newPerm == mhc.activePerm && mhc.permNames[newPerm] == mhc.profileName) return true;
        if (!mhc.previewScanoutName.empty()) {
            // The overlay applies this profile as it was when the live edit began; another variant under it
            // would be applied twice. The edit's own re-bake installs the right variant at its end.
            std::cout << "MHC perm: swap to P" << (int)newPerm << " for monitor " << monitorIndex
                      << " waits for the live edit" << std::endl;
            return false;
        }
        oldName = mhc.profileName;
        newName = mhc.permNames[newPerm];
        newPath = mhc.permPaths[newPerm];
    }

    if (newName.empty()) return false;

    // Swap ICC profiles via Windows Color Management
    RemoveMHC2Profile(oldName, displayInfo.adapterId, displayInfo.sourceId, isHDR);
    if (!ReassociateMHC2Profile(newName, displayInfo.adapterId, displayInfo.sourceId, isHDR)) {
        // The variant is only a file in the color directory until this association (EnsureMhcPermProfile no longer
        // associates it on the way): if it fails, put the profile that was on back, and the settings keep saying so.
        if (!oldName.empty()) ReassociateMHC2Profile(oldName, displayInfo.adapterId, displayInfo.sourceId, isHDR);
        std::cerr << "MHC perm: swap to P" << (int)newPerm << " for monitor " << monitorIndex
                  << " failed to associate; the previous profile stays" << std::endl;
        return false;
    }

    // Update state
    {
        std::lock_guard<std::mutex> lock(g_monitorSettingsMutex);
        if (monitorIndex < 0 || monitorIndex >= (int)g_gui.monitorSettings.size()) return false;
        auto& mhc = isHDR ? g_gui.monitorSettings[monitorIndex].hdrMHC
                           : g_gui.monitorSettings[monitorIndex].sdrMHC;
        mhc.activePerm = newPerm;
        mhc.profileName = newName;
        mhc.profilePath = newPath;
    }

    UpdateMhcFlagsLive(monitorIndex);
    std::cout << "MHC perm: swapped to P" << (int)newPerm << " for monitor " << monitorIndex
              << (isHDR ? " HDR" : " SDR") << std::endl;
    return true;
}

bool SwapMhcToPermutation(int monitorIndex, bool isHDR, uint8_t newPerm) {
    std::lock_guard<std::mutex> swap(g_mhcSwapMutex);
    return SwapMhcToPermutationLocked(monitorIndex, isHDR, newPerm);
}

bool SwapMhcPermBits(int monitorIndex, bool isHDR, uint8_t setBits, uint8_t clearBits) {
    std::lock_guard<std::mutex> swap(g_mhcSwapMutex);
    uint8_t active;
    {
        std::lock_guard<std::mutex> lock(g_monitorSettingsMutex);
        if (monitorIndex < 0 || monitorIndex >= (int)g_gui.monitorSettings.size()) return false;
        active = (isHDR ? g_gui.monitorSettings[monitorIndex].hdrMHC : g_gui.monitorSettings[monitorIndex].sdrMHC).activePerm;
    }
    return SwapMhcToPermutationLocked(monitorIndex, isHDR, (uint8_t)((active | setBits) & ~clearBits));
}

// ----------------------------------------------------------------------------
// Live edit preview scanout (mhc_preview.h): while the overlay applies a display's profile, scanout runs a transient
// identity profile with the same luminance metadata.
// ----------------------------------------------------------------------------

const std::wstring& MhcScanoutName(const MHCSettings& m) {
    return m.previewScanoutName.empty() ? m.profileName : m.previewScanoutName;
}

std::wstring EngagePassthroughScanout(int monitorIndex, bool isHDR, const MHCSettings& mhc) {
    if (!IsMHC2ApiAvailable()) return L"";
    DisplayInfo displayInfo;
    if (!GetDisplayInfoForMonitor(monitorIndex, displayInfo)) return L"";

    // Both stages bypassed: identity matrix + identity LUTs, the full profile's luminance metadata (so HDR
    // applications are told the same peak while the edit runs — the installed variant's, Windows tone map included).
    MHC2ProfileParams params;
    if (!BuildMHC2ParamsForPerm(mhc, isHDR, monitorIndex,
                                (uint8_t)(MHCSettings::PERM_NOPRIM | MHCSettings::PERM_NOGRAY |
                                          (mhc.activePerm & MHCSettings::PERM_PEAK_MAX)), params))
        return L"";
    std::vector<uint8_t> profileData;
    if (!GenerateMHC2Profile(params, profileData)) return L"";

    wchar_t monTag[8];
    swprintf_s(monTag, L"Mon%d", monitorIndex);
    std::wstring profileName = L"DesktopLUT_" + std::wstring(monTag) + (isHDR ? L"_HDR" : L"_SDR")
        + L"_Passthru_" + NextMhcUniqueStamp() + L".icm";
    wchar_t tempDir[MAX_PATH];
    GetTempPathW(MAX_PATH, tempDir);
    std::wstring tempPath = std::wstring(tempDir) + profileName;
    if (!WriteMHC2Profile(profileData, tempPath)) return L"";

    // InstallMHC2Profile copies to the system color dir AND associates as the mode's active default.
    if (!InstallMHC2Profile(tempPath, displayInfo.adapterId, displayInfo.sourceId, isHDR)) {
        DeleteFileW(tempPath.c_str());
        return L"";
    }
    DeleteFileW(tempPath.c_str());
    std::cout << "MHC: preview scanout (identity) engaged for monitor " << monitorIndex << (isHDR ? " HDR" : " SDR")
              << std::endl;
    return profileName;
}

void DisengagePassthroughScanout(int monitorIndex, bool isHDR, const std::wstring& passthroughName) {
    if (passthroughName.empty()) return;
    DisplayInfo displayInfo;
    if (GetDisplayInfoForMonitor(monitorIndex, displayInfo))
        RemoveMHC2ProfileQuiet(passthroughName, displayInfo.adapterId, displayInfo.sourceId, isHDR);
    wchar_t sysDir[MAX_PATH];
    GetSystemDirectory(sysDir, MAX_PATH);
    DeleteFileW((std::wstring(sysDir) + L"\\spool\\drivers\\color\\" + passthroughName).c_str());
    std::cout << "MHC: preview scanout dropped for monitor " << monitorIndex << (isHDR ? " HDR" : " SDR") << std::endl;
}

// ----------------------------------------------------------------------------
// Identity (neutral) MHC2 profile on explicit Remove / disable (see mhc.h). Windows keeps
// applying the LAST associated MHC2 transform after a disassociation (HW-proven 2026-09-03 /
// 2026-09-23), so an explicit Remove/disable associates this identity profile FIRST and only
// then disassociates the old profile. These helpers briefly take g_monitorSettingsMutex (to read
// the display's settings slot) — call them WITHOUT it held.
// ----------------------------------------------------------------------------

float MhcIdentityPeakNits(const MonitorSettings& ms, bool isHDR) {
    // What the removed profile carried (its configured peak, or the params default) — the PANEL's, never the Windows
    // tone map's 10000: an identity profile stays associated with nothing of DesktopLUT's running it (after a Remove,
    // across an exit, a reboot), and Windows re-applies its tags at every association. While the bypass is wanted the
    // DisplayConfig override carries the 10000 over it (windows_tonemap.cpp: no profile of ours = the override).
    return MhcProfileMetadataPeakNits(isHDR ? ms.hdrMHC : ms.sdrMHC, isHDR);
}

// Persistent [Display<slot>] storage slot of live monitor `monitorIndex` (-1 = unidentified).
static int SettingsSlotForMonitor(int monitorIndex) {
    std::lock_guard<std::mutex> lock(g_monitorSettingsMutex);
    if (monitorIndex < 0 || monitorIndex >= (int)g_gui.monitorSettings.size()) return -1;
    return g_gui.monitorSettings[monitorIndex].slot;
}

static std::wstring EngageIdentityForDisplay(int monitorIndex, bool isHDR, float peakNits, const DisplayInfo& di) {
    std::wstring monitorName = L"Monitor";
    {
        std::lock_guard<std::mutex> lock(g_monitorSettingsMutex);
        if (monitorIndex >= 0 && monitorIndex < (int)g_gui.monitorNames.size())
            monitorName = g_gui.monitorNames[monitorIndex];
    }
    // The display's full-frame luminance in lumi, as its HDR profiles carry it (BuildMHC2ParamsForPerm).
    MHC2ProfileParams params = BuildIdentityStandInMHC2Params(
        isHDR, peakNits, isHDR ? MhcEdidFullFrameNits(monitorIndex) : 0.0f, monitorName + L" (identity)");

    std::vector<uint8_t> profileData;
    if (!GenerateMHC2Profile(params, profileData)) return L"";

    const std::wstring profileName =
        MhcIdentityProfileName(SettingsSlotForMonitor(monitorIndex), monitorIndex, isHDR);
    wchar_t tempDir[MAX_PATH];
    GetTempPathW(MAX_PATH, tempDir);
    std::wstring tempPath = std::wstring(tempDir) + profileName;
    if (!WriteMHC2Profile(profileData, tempPath)) return L"";

    // Copies to the system color dir (replacing a previous identity file of the same name — only
    // ever this display's own, the name is keyed by its settings slot) and associates it as the
    // active default for the mode.
    bool ok = InstallMHC2Profile(tempPath, di.adapterId, di.sourceId, isHDR);
    DeleteFileW(tempPath.c_str());
    if (!ok) return L"";
    std::wcout << L"MHC: identity profile '" << profileName << L"' associated for monitor "
               << monitorIndex << (isHDR ? L" HDR" : L" SDR") << L" (peak metadata "
               << (isHDR ? params.peakNits : 80.0f) << L" nits)" << std::endl;
    return profileName;
}

std::wstring EngageIdentityMhcProfile(int monitorIndex, bool isHDR, float peakNits) {
    if (!IsMHC2ApiAvailable()) return L"";
    DisplayInfo di;
    if (!GetDisplayInfoForMonitor(monitorIndex, di)) return L"";
    return EngageIdentityForDisplay(monitorIndex, isHDR, peakNits, di);
}

std::wstring ReplaceMhcProfileWithIdentity(int monitorIndex, bool isHDR, float peakNits,
                                           const std::wstring& oldProfileName) {
    if (!IsMHC2ApiAvailable()) return L"";
    DisplayInfo di;
    if (!GetDisplayInfoForMonitor(monitorIndex, di)) return L"";

    // 1) identity becomes the active default while the old profile is still associated...
    std::wstring identityName = EngageIdentityForDisplay(monitorIndex, isHDR, peakNits, di);
    if (identityName.empty()) {
        std::cerr << "MHC: identity profile association FAILED for monitor " << monitorIndex
                  << (isHDR ? " HDR" : " SDR") << " — removing the old profile anyway; Windows may "
                  << "keep applying its last MHC2 transform" << std::endl;
    }
    // 2) ...then the old one is disassociated — never a window with nothing associated.
    if (!oldProfileName.empty() && !IsMhcIdentityProfileName(oldProfileName)) {
        RemoveMHC2Profile(oldProfileName, di.adapterId, di.sourceId, isHDR);
    }
    return identityName;
}

static void DisengageIdentityForDisplay(int monitorIndex, bool isHDR, const DisplayInfo& di) {
    // Quiet removals (no-ops when not associated). Both key forms: a display that was engaged as
    // Mon<N> before it was given a settings slot still gets its stand-in dropped.
    const int slot = SettingsSlotForMonitor(monitorIndex);
    RemoveMHC2ProfileQuiet(MhcIdentityProfileName(slot, monitorIndex, isHDR), di.adapterId, di.sourceId, isHDR);
    if (slot >= 0)
        RemoveMHC2ProfileQuiet(MhcIdentityProfileName(-1, monitorIndex, isHDR), di.adapterId, di.sourceId, isHDR);
}

void DisengageIdentityMhcProfile(int monitorIndex, bool isHDR) {
    if (!IsMHC2ApiAvailable()) return;
    DisplayInfo di;
    if (!GetDisplayInfoForMonitor(monitorIndex, di)) return;
    DisengageIdentityForDisplay(monitorIndex, isHDR, di);
}

// A desktop gamma switch whose profile swap did not land (a variant that could not be built or associated, or a live
// edit holding the display): RetryDgSwap replays it toward the mode in force then, so the screen does not stay on the
// other gamma for the session (the swap keeps the previous profile and settings on a failure).
static std::atomic<bool> g_dgSwapRetry{ false };
static std::atomic<int> g_dgSwapRetries{ 0 };
constexpr int kMaxDgSwapRetries = 8;   // verify ticks (~2 min); any later switch arms it afresh
constexpr const wchar_t* kDgSwapKey = L"dg-swap";   // notify condition: the swap gave up; the next one that lands ends it

static bool SwapDgAll(bool dgEnabled);

bool SwapDgForAllMonitors(bool dgEnabled) {
    const bool ok = SwapDgAll(dgEnabled);
    g_dgSwapRetries.store(0);
    g_dgSwapRetry.store(!ok);
    if (ok) notify::Resolve(-1, L"mhc", kDgSwapKey);   // every display has the asked-for variant: an old failure is over
    if (!ok) std::cerr << "MHC perm: desktop gamma " << (dgEnabled ? "on" : "off") << " did not reach every display; will retry" << std::endl;
    return ok;
}

void RetryDgSwap() {
    if (!g_dgSwapRetry.load()) return;
    // A calibration or live edit owns the profiles until it ends (the edit's re-bake installs its own variant), and
    // an open MHC dialog holds a reference into the settings: wait.
    if (IsCalibrationOrLiveEditActive() || g_mhcEditDialogOpen.load()) return;
    const bool dg = g_desktopGammaMode.load();
    if (SwapDgAll(dg)) {
        g_dgSwapRetry.store(false);
        notify::Resolve(-1, L"mhc", kDgSwapKey);
        std::cout << "MHC perm: desktop gamma " << (dg ? "on" : "off") << " retry landed" << std::endl;
        return;
    }
    if (g_dgSwapRetries.fetch_add(1) + 1 >= kMaxDgSwapRetries) {
        g_dgSwapRetry.store(false);
        notify::PostCondition(notify::Sev::Warning, -1, L"mhc", kDgSwapKey,
                              dg ? L"Desktop gamma could not be switched on" : L"Desktop gamma could not be switched off",
                              L"The MHC profile variant could not be swapped in");
    }
}

static bool SwapDgAll(bool dgEnabled) {
    bool ok = true;
    // First pass: auto-generate identity MHC profiles for monitors that have
    // DG enabled in settings but no MHC profile yet (DG needs MHC to carry it)
    if (dgEnabled) {
        std::vector<int> needGenerate;
        {
            std::lock_guard<std::mutex> lock(g_monitorSettingsMutex);
            for (int i = 0; i < (int)g_gui.monitorSettings.size(); i++) {
                auto& mhc = g_gui.monitorSettings[i].hdrMHC;
                if (!mhc.enabled && mhc.desktopGammaEnabled)
                    needGenerate.push_back(i);
            }
        }
        for (int i : needGenerate) {
            GenerateAndInstallMhcProfile(i, true);
        }
    }

    // Second pass: swap permutations for all monitors with active MHC profiles
    int numMonitors;
    {
        std::lock_guard<std::mutex> lock(g_monitorSettingsMutex);
        numMonitors = (int)g_gui.monitorSettings.size();
    }

    for (int i = 0; i < numMonitors; i++) {
        bool needSwap = false;
        uint8_t newPerm = 0;
        {
            std::lock_guard<std::mutex> lock(g_monitorSettingsMutex);
            if (i >= (int)g_gui.monitorSettings.size()) break;
            auto& mhc = g_gui.monitorSettings[i].hdrMHC;
            if (mhc.profileName.empty() || !mhc.enabled) continue;
            // Never swap a monitor with desktopGammaEnabled==false (or hotkey-paused) into PERM_DG.
            if (dgEnabled && (!mhc.desktopGammaEnabled || mhc.dgHotkeyOff)) continue;

            newPerm = mhc.activePerm;
            if (dgEnabled) newPerm |= MHCSettings::PERM_DG;
            else           newPerm &= ~MHCSettings::PERM_DG;

            if (newPerm != mhc.activePerm) needSwap = true;
        }

        if (needSwap && !SwapMhcPermBits(i, true, dgEnabled ? MHCSettings::PERM_DG : 0,
                                         dgEnabled ? 0 : MHCSettings::PERM_DG)) ok = false;
    }
    return ok;
}

// ----------------------------------------------------------------------------
// Desktop gamma: the active HDR variant against what should be on screen
// ----------------------------------------------------------------------------
// The PERM_DG bit of an HDR profile's active permutation is derived state: it must say "desktop gamma is baked into
// scanout" exactly when the display's setting asks for it (desktopGammaEnabled), the user's mode is on
// (g_userDesktopGammaMode: the hotkey), no whitelisted app holds it off (g_gammaWhitelistActive) and DWM is not doing
// the gamma itself (BoostSDRLuminance spliced). Two ways it went wrong:
//   * stale at startup: the INI says HDR_MHCDesktopGamma=false while the saved active permutation still carries the
//     bit (38 = PEAK_MAX|GS|DG, where 36 is meant) — the start re-associated the DG variant and nothing ever swapped
//     it, because every swap is driven by a CHANGE of the mode;
//   * the splice appeared or went away while the profile was on screen: ComputeMhcPermutation leaves the bit out of
//     new bakes, but the variant already associated kept it (double gamma), or lost it for good (no gamma).
bool PlanMhcDesktopGammaPermSync(bool enabled, bool hasProfile, bool desktopGammaEnabled, int activePerm,
                                 bool sdrGammaSpliced, bool gammaWhitelistActive, bool userDesktopGammaMode,
                                 int* outTargetPerm) {
    if (outTargetPerm) *outTargetPerm = activePerm;
    if (!enabled || !hasProfile) return false;   // no profile of ours on the HDR list: nothing on screen to put right
    const bool wantDg = desktopGammaEnabled && userDesktopGammaMode && !gammaWhitelistActive && !sdrGammaSpliced;
    const int flipped = wantDg ? (activePerm | MHCSettings::PERM_DG) : (activePerm & ~MHCSettings::PERM_DG);
    const int target = NormalizeMhcPerm(static_cast<uint8_t>(flipped & 0xFF));   // a bypassed grayscale stage has no DG
    if (outTargetPerm) *outTargetPerm = target;
    return target != activePerm;
}

namespace {
struct DgPermSync {
    int index = -1;
    bool wantDg = false;
};

// The HDR profiles whose active permutation's desktop-gamma bit disagrees with the plan. `*held` (optional): one of
// them is under a live edit's preview scanout (the edit's own re-bake installs the right variant at its end).
std::vector<DgPermSync> CollectDgPermSyncs(bool* held) {
    if (held) *held = false;
    // Outside the settings lock: it reads the process list (cached) and a kernel object.
    // The live switch's hold counts as the splice (the variants step aside BEFORE the flag is published, and stay
    // aside until the splice is confirmed gone). Under the mixed HDR + ACM SDR guard, an HDR display whose SDR white
    // level leaves it stock (<= 81 nits, bit set in the mask) is planned as "not spliced": it keeps its desktop gamma.
    const bool spliced = IsDwmSdrGammaSplicedForCurrentDwm() || Cp4HoldsMhcDesktopGamma();
    const uint32_t guardKeepsDg = Cp4AcmGuardKeepDgMask();
    // The user's pause of the per-surface switch plans every display as "no desktop gamma" (SdrGammaKeepsMhcDgOut: the
    // same rule for new bakes), the guard's low-boost displays included.
    const bool paused = SdrGammaUserPaused();
    const bool whitelist = g_gammaWhitelistActive.load();
    const bool userDg = g_userDesktopGammaMode.load();
    std::vector<DgPermSync> out;
    std::lock_guard<std::mutex> lock(g_monitorSettingsMutex);
    for (int i = 0; i < (int)g_gui.monitorSettings.size(); i++) {
        const MHCSettings& mhc = g_gui.monitorSettings[i].hdrMHC;
        const bool splicedHere = paused || (spliced && !(i < 32 && ((guardKeepsDg >> i) & 1u)));
        int target = 0;
        if (!PlanMhcDesktopGammaPermSync(mhc.enabled, !mhc.profileName.empty(),
                                         mhc.desktopGammaEnabled && !mhc.dgHotkeyOff,
                                         mhc.activePerm, splicedHere, whitelist, userDg, &target))
            continue;
        const bool wantDg = (target & MHCSettings::PERM_DG) != 0;
        if (wantDg == ((mhc.activePerm & MHCSettings::PERM_DG) != 0)) continue;   // only this bit is synced here
        if (!mhc.previewScanoutName.empty()) {
            if (held) *held = true;
            continue;
        }
        out.push_back({ i, wantDg });
    }
    return out;
}
}  // namespace

bool MhcDesktopGammaPermSyncPending() {
    bool held = false;
    return !CollectDgPermSyncs(&held).empty() || held;
}

void ReconcileMhcDesktopGammaPerm() {
    // A calibration or live edit owns the profiles until it ends (the edit's re-bake installs its own variant), and
    // an open MHC dialog holds a reference into the settings: wait. The callers (the MHC verify tick, the hook
    // watchdog while MhcDesktopGammaPermSyncPending, the injection notice) come back.
    if (IsCalibrationOrLiveEditActive() || g_mhcEditDialogOpen.load()) return;
    // A swap that keeps failing (a variant that cannot be built or associated) is retried with a growing pause, not on
    // every tick of every caller: 5 s, 10 s, ... up to about 5 min. GUI thread only, so plain statics.
    static ULONGLONG s_notBeforeMs = 0;
    static int s_failures = 0;
    if (s_failures > 0 && GetTickCount64() < s_notBeforeMs) return;
    bool swapped = false, failed = false;
    // Two passes: the whitelist thread and the hotkey swap the same bit (serialized inside SwapMhcPermBits, but
    // decided on their own reading of the mode), so what was planned may be stale by the time it lands.
    for (int pass = 0; pass < 2; pass++) {
        const std::vector<DgPermSync> todo = CollectDgPermSyncs(nullptr);
        if (todo.empty()) break;
        // The processing thread's start pass re-associates the active profile under this lock, and re-bakes hold it:
        // a swap beside either could leave the other variant associated. Never wait for it on the GUI thread.
        std::unique_lock<std::mutex> maintenance(g_mhcMaintenanceMutex, std::try_to_lock);
        if (!maintenance.owns_lock()) break;    // contended, not failed: the caller's next tick tries again
        bool anyLanded = false;
        failed = false;
        for (const DgPermSync& s : todo) {
            std::cout << "MHC perm: monitor " << s.index << " HDR: desktop gamma "
                      << (s.wantDg ? "belongs in" : "does not belong in") << " the active variant; syncing" << std::endl;
            if (SwapMhcPermBits(s.index, true, s.wantDg ? MHCSettings::PERM_DG : 0,
                                s.wantDg ? 0 : MHCSettings::PERM_DG))
                anyLanded = true;
            else
                failed = true;
        }
        if (anyLanded) swapped = true;
        if (!anyLanded) break;   // nothing moved: the pause below, then the next call retries
    }
    if (failed) {
        const int step = (std::min)(s_failures, 6);
        s_failures++;
        s_notBeforeMs = GetTickCount64() + (5000ull << step);   // 5 s .. 320 s
    } else {
        s_failures = 0;
        s_notBeforeMs = 0;
    }
    if (swapped) {
        SaveSettings();                 // the active variant: the next start re-associates this one
        GuiNotifySettingsChanged(-1);
    }
}

bool HdrFirstInstallRecords(const MHCSettings& m, bool isHDR) {
    const bool measured = !m.sourceFilePath.empty() || (m.baseGrayscale.enabled && !m.baseGrayscale.points.empty());
    return isHDR && m.profileName.empty() && !measured;
}

void ApplyHdrFirstInstallRecord(MHCSettings& m, const act::NeutralPeak& peak, const std::wstring& defaultProfile,
                                bool defaultIsOurs) {
    m.panelPeakNits = peak.nits;
    if (!defaultIsOurs) m.priorDefaultProfile = defaultProfile;   // our own (an identity left by a Remove): kept as it was
}

namespace {

// The display at a live index, enumerated afresh (any thread: g_gui.monitors is the GUI thread's).
HMONITOR MonitorAt(int index) {
    std::vector<HMONITOR> mons;
    EnumDisplayMonitors(nullptr, nullptr,
                        [](HMONITOR h, HDC, LPRECT, LPARAM lp) -> BOOL {
                            reinterpret_cast<std::vector<HMONITOR>*>(lp)->push_back(h);
                            return TRUE;
                        },
                        reinterpret_cast<LPARAM>(&mons));
    return index >= 0 && index < (int)mons.size() ? mons[index] : nullptr;
}

// Before the first HDR profile of ours goes on a display whose profile carries no measured peak (every route: the
// Pipeline page's one step, GRAYSCALE's DESKTOP GAMMA switch, the desktop gamma hotkey / whitelist swap, the start
// pass, the pipe): what Windows reports for its peak now and which profile is its HDR default, recorded in the
// settings (and in `copy`, which the bake reads) — the profile tells HDR apps what they were told before it, and the
// one step's switch-off gives the user's own default back. Any thread (no GUI-thread caches).
void RecordStateBeforeFirstHdrProfile(int monitorIndex, MHCSettings& copy) {
    DisplayInfo di;
    if (!GetDisplayInfoForMonitor(monitorIndex, di)) return;
    const HMONITOR h = MonitorAt(monitorIndex);
    DXGI_OUTPUT_DESC1 desc = {};
    const bool inHdr = h && QueryFreshOutputDesc(h, desc) && desc.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
    const std::wstring def = QueryDisplayDefaultProfile(di.adapterId, di.sourceId, true);
    const bool defOurs = act::IsDesktopLutProfileName(def);
    float edid = 0.0f;
    {
        std::vector<BYTE> bytes;
        EdidHdrLuminance lum;
        if (!di.devicePath.empty() && ReadEDIDForDisplay(di, bytes) && ParseEDIDHdrLuminance(bytes.data(), bytes.size(), lum))
            edid = lum.maxNits;
    }
    const act::NeutralPeak peak = act::DecideNeutralProfilePeak(copy.panelPeakNits, inHdr, desc.MaxLuminance, defOurs, edid);
    ApplyHdrFirstInstallRecord(copy, peak, def, defOurs);
    {
        std::lock_guard<std::mutex> lock(g_monitorSettingsMutex);
        if (monitorIndex >= 0 && monitorIndex < (int)g_gui.monitorSettings.size())
            ApplyHdrFirstInstallRecord(g_gui.monitorSettings[monitorIndex].hdrMHC, peak, def, defOurs);
    }
    std::wcout << L"[MHC] monitor " << monitorIndex << L": first HDR profile of ours: peak " << peak.nits
               << L" nits (Windows reported " << desc.MaxLuminance << L", EDID " << edid << L"), HDR default before: "
               << (def.empty() ? L"none" : def.c_str()) << std::endl;
}

}  // namespace

// Generate, write, and install MHC2 ICC profile from current MHCSettings
// Updates mhc.enabled/profilePath/profileName on success, calls UpdateMhcFlagsLive
// Returns true if profile was generated and installed successfully
bool GenerateAndInstallMhcProfile(int monitorIndex, bool isHDR) {
    if (!IsMHC2ApiAvailable()) return false;

    // Serialize against permutation swaps and re-bakes (lock order:
    // g_mhcMaintenanceMutex -> g_mhcSwapMutex -> g_monitorSettingsMutex -> g_monitorsMutex).
    std::lock_guard<std::mutex> swapLock(g_mhcSwapMutex);

    // Snapshot settings under lock — this runs off the GUI thread too (e.g. via
    // SwapDgForAllMonitors on the whitelist/render thread), so we must not hold a live
    // reference into g_gui.monitorSettings across the I/O below: the GUI thread can
    // reassign the wstring fields or resize the vector (WM_DISPLAYCHANGE) concurrently.
    MHCSettings mhcCopy;
    {
        std::lock_guard<std::mutex> lock(g_monitorSettingsMutex);
        if (monitorIndex < 0 || monitorIndex >= (int)g_gui.monitorSettings.size()) return false;
        mhcCopy = isHDR ? g_gui.monitorSettings[monitorIndex].hdrMHC
                        : g_gui.monitorSettings[monitorIndex].sdrMHC;
    }
    if (HdrFirstInstallRecords(mhcCopy, isHDR)) RecordStateBeforeFirstHdrProfile(monitorIndex, mhcCopy);

    // Built for the variant the settings ask for, stage bypasses included: the profile filed under that
    // permutation must be the one on screen.
    const uint8_t installPerm = ComputeMhcPermutation(mhcCopy, isHDR, monitorIndex);
    MHC2ProfileParams params;
    if (!BuildMHC2ParamsForPerm(mhcCopy, isHDR, monitorIndex, installPerm, params)) return false;   // nothing installed

    std::vector<uint8_t> profileData;
    if (!GenerateMHC2Profile(params, profileData)) return false;

    DisplayInfo displayInfo;
    if (!GetDisplayInfoForMonitor(monitorIndex, displayInfo)) return false;

    // Use unique filename each time to bypass Windows profile caching
    wchar_t monTag[8];
    swprintf_s(monTag, L"Mon%d", monitorIndex);
    std::wstring profileName = L"DesktopLUT_" + std::wstring(monTag)
        + L"_" + (isHDR ? L"HDR" : L"SDR") + TrimNameTag(params) + L"_" + NextMhcUniqueStamp() + L".icm";

    // Write to temp directory - InstallColorProfileW copies to system color dir
    wchar_t tempDir[MAX_PATH];
    GetTempPathW(MAX_PATH, tempDir);
    std::wstring tempPath = std::wstring(tempDir) + profileName;

    // Old profile to retire once the new one is in.
    //   ACTIVE (enabled + named): still the associated default — disassociate it before the install
    //     and re-associate it on failure (rollback), as before.
    //   NAMED BUT DISABLED (after mhc.remove / calibration.enter, which swapped in the identity
    //     profile): already out of scanout — only a quiet removal + file cleanup, and NO rollback
    //     re-association (that would put a removed profile back over its identity stand-in).
    const std::wstring oldProfileName = mhcCopy.profileName;
    const bool oldActive = mhcCopy.enabled && !oldProfileName.empty();

    if (!WriteMHC2Profile(profileData, tempPath)) return false;

    // Remove old profile AFTER new one is written and ready to install
    if (oldActive) {
        RemoveMHC2Profile(oldProfileName, displayInfo.adapterId, displayInfo.sourceId, isHDR);
    } else if (!oldProfileName.empty() && !IsMhcIdentityProfileName(oldProfileName)) {
        RemoveMHC2ProfileQuiet(oldProfileName, displayInfo.adapterId, displayInfo.sourceId, isHDR);
    }

    if (!InstallMHC2Profile(tempPath, displayInfo.adapterId, displayInfo.sourceId, isHDR)) {
        DeleteFileW(tempPath.c_str());
        // Rollback: re-associate old profile if it was the active one and still exists
        if (oldActive) {
            ReassociateMHC2Profile(oldProfileName, displayInfo.adapterId, displayInfo.sourceId, isHDR);
        }
        return false;
    }
    DeleteFileW(tempPath.c_str());

    // A real profile is the active default again: drop the identity stand-in left by an earlier
    // Remove/disable (a lingering non-default entry could be re-brokered to during a mode switch
    // or a later regenerate's remove→install gap).
    DisengageIdentityForDisplay(monitorIndex, isHDR, displayInfo);

    // Clean up old profile file only after new profile is confirmed installed (keep if a foreign-store display's own
    // key still names it as hardware evidence — mhc_fallback.h).
    if (!oldProfileName.empty() && !IsMhcIdentityProfileName(oldProfileName) &&
        _wcsicmp(oldProfileName.c_str(), profileName.c_str()) != 0 &&
        !MhcFallbackKeepsProfileFile(oldProfileName)) {
        wchar_t sysDir[MAX_PATH];
        GetSystemDirectory(sysDir, MAX_PATH);
        std::wstring oldPath = std::wstring(sysDir) + L"\\spool\\drivers\\color\\" + oldProfileName;
        DeleteFileW(oldPath.c_str());
    }

    // Store the system color directory path
    wchar_t sysDir[MAX_PATH];
    GetSystemDirectory(sysDir, MAX_PATH);
    std::wstring profilePath = std::wstring(sysDir) + L"\\spool\\drivers\\color\\" + profileName;

    const uint8_t perm = installPerm;

    {
        std::lock_guard<std::mutex> lock(g_monitorSettingsMutex);
        if (monitorIndex < 0 || monitorIndex >= (int)g_gui.monitorSettings.size()) return false;
        auto& mhc = isHDR ? g_gui.monitorSettings[monitorIndex].hdrMHC
                          : g_gui.monitorSettings[monitorIndex].sdrMHC;
        // Clear all old cached permutation profiles (base data changed)
        ClearPermCache(mhc, monitorIndex, isHDR, false);
        mhc.enabled = true;
        mhc.matrixRebakePending = false;   // baked just now, by this build's maths
        mhc.profilePath = profilePath;
        mhc.profileName = profileName;
        // Describes the imported curve; a grayscale-bypassed bake carries none and must not erase it.
        if (!(perm & MHCSettings::PERM_NOGRAY)) mhc.hasPerChannelTRC = params.hasPerChannelTRC || params.hasPrecomputedCorrection;
        mhc.activePerm = perm;
        mhc.permNames[perm] = profileName;
        mhc.permPaths[perm] = profilePath;
        mhc.permDgWhiteNits[perm] = DgBakeStamp(params);
        mhc.permTrimStamp[perm] = TrimBakeStamp(params);
    }
    UpdateMhcFlagsLive(monitorIndex);
    return true;
}

// Write + install a regenerated profile (params) in place of mhcCopy's installed one, then record it as
// the active permutation `perm` and drop the cached variants (baked from the previous data). Shared by
// RegenerateMhcIfActive and RebakeHdrMhcForSdrWhite. Returns false (old profile kept) on any failure.
static bool ReplaceInstalledMhcProfile(int monitorIndex, bool isHDR, const MHCSettings& mhcCopy,
                                       const MHC2ProfileParams& params, uint8_t perm) {
    // Serialize against concurrent permutation swaps and full installs so oldProfileName/oldActive
    // reflect what is actually associated on screen and ClearPermCache cannot race a swap.
    std::lock_guard<std::mutex> swapLock(g_mhcSwapMutex);

    std::wstring oldProfileName = mhcCopy.profileName;
    bool oldActive = mhcCopy.enabled;
    std::wstring previewScanout = mhcCopy.previewScanoutName;
    {
        std::lock_guard<std::mutex> lock(g_monitorSettingsMutex);
        if (monitorIndex < 0 || monitorIndex >= (int)g_gui.monitorSettings.size()) return false;
        const auto& live = isHDR ? g_gui.monitorSettings[monitorIndex].hdrMHC
                                 : g_gui.monitorSettings[monitorIndex].sdrMHC;
        oldProfileName = live.profileName;
        oldActive = live.enabled;
        previewScanout = live.previewScanoutName;
    }

    if (!previewScanout.empty()) {
        // A live edit's overlay applies the profile (mhc_preview.h): a re-bake under it would be applied twice.
        // The edit re-bakes when it ends.
        std::cout << "[MHC] monitor " << monitorIndex << (isHDR ? " HDR" : " SDR")
                  << ": re-bake waits for the live edit" << std::endl;
        return false;
    }
    std::vector<uint8_t> profileData;
    if (!GenerateMHC2Profile(params, profileData)) return false;

    DisplayInfo displayInfo;
    if (!GetDisplayInfoForMonitor(monitorIndex, displayInfo)) return false;

    // Unique filename to bypass caching
    wchar_t monTag[8];
    swprintf_s(monTag, L"Mon%d", monitorIndex);
    std::wstring newProfileName = L"DesktopLUT_" + std::wstring(monTag)
        + L"_" + (isHDR ? L"HDR" : L"SDR") + TrimNameTag(params) + L"_" + NextMhcUniqueStamp() + L".icm";

    wchar_t tempDir[MAX_PATH];
    GetTempPathW(MAX_PATH, tempDir);
    std::wstring tempPath = std::wstring(tempDir) + newProfileName;

    // Save old profile info for rollback if new install fails. A named-but-DISABLED old profile
    // (mhc.remove / calibration.enter swapped in the identity profile) is already out of scanout:
    // quiet removal only, and no rollback re-association (see GenerateAndInstallMhcProfile).

    if (!WriteMHC2Profile(profileData, tempPath)) return false;

    // Remove old profile AFTER new one is written and ready to install
    if (oldActive) RemoveMHC2Profile(oldProfileName, displayInfo.adapterId, displayInfo.sourceId, isHDR);
    else RemoveMHC2ProfileQuiet(oldProfileName, displayInfo.adapterId, displayInfo.sourceId, isHDR);

    if (!InstallMHC2Profile(tempPath, displayInfo.adapterId, displayInfo.sourceId, isHDR)) {
        std::cerr << "RegenerateMhcIfActive: InstallMHC2Profile failed for monitor "
                  << monitorIndex << (isHDR ? " HDR" : " SDR") << std::endl;
        DeleteFileW(tempPath.c_str());
        // Rollback: re-associate old profile if it was the active one and still exists
        if (oldActive && !oldProfileName.empty()) {
            ReassociateMHC2Profile(oldProfileName, displayInfo.adapterId, displayInfo.sourceId, isHDR);
        }
        return false;
    }
    DeleteFileW(tempPath.c_str());

    // Real profile active again — drop any identity stand-in (see GenerateAndInstallMhcProfile).
    DisengageIdentityForDisplay(monitorIndex, isHDR, displayInfo);

    // Clean up old profile file only after new one is confirmed installed (keep if needed as hardware evidence).
    if (!oldProfileName.empty() && !IsMhcIdentityProfileName(oldProfileName) &&
        _wcsicmp(oldProfileName.c_str(), newProfileName.c_str()) != 0 &&
        !MhcFallbackKeepsProfileFile(oldProfileName)) {
        wchar_t sysDir[MAX_PATH];
        GetSystemDirectory(sysDir, MAX_PATH);
        std::wstring oldPath = std::wstring(sysDir) + L"\\spool\\drivers\\color\\" + oldProfileName;
        DeleteFileW(oldPath.c_str());
    }

    // Update stored name — profile is now active, ensure enabled is true
    wchar_t sysDir2[MAX_PATH];
    GetSystemDirectory(sysDir2, MAX_PATH);
    {
        std::lock_guard<std::mutex> lock(g_monitorSettingsMutex);
        if (monitorIndex < 0 || monitorIndex >= (int)g_gui.monitorSettings.size()) return false;
        auto& mhc = isHDR ? g_gui.monitorSettings[monitorIndex].hdrMHC
                          : g_gui.monitorSettings[monitorIndex].sdrMHC;
        // Clear all cached permutation profiles (base data changed, variants are stale)
        ClearPermCache(mhc, monitorIndex, isHDR, false);
        mhc.enabled = true;
        mhc.matrixRebakePending = false;   // whatever asked for this bake, it carries this build's maths
        mhc.profilePath = std::wstring(sysDir2) + L"\\spool\\drivers\\color\\" + newProfileName;
        mhc.profileName = newProfileName;
        if (!(perm & MHCSettings::PERM_NOGRAY)) mhc.hasPerChannelTRC = params.hasPerChannelTRC || params.hasPrecomputedCorrection;
        mhc.activePerm = perm;
        mhc.permNames[perm] = newProfileName;
        mhc.permPaths[perm] = mhc.profilePath;
        mhc.permDgWhiteNits[perm] = DgBakeStamp(params);
        mhc.permTrimStamp[perm] = TrimBakeStamp(params);
    }
    UpdateMhcFlagsLive(monitorIndex);
    return true;
}

// Auto-regenerate and reinstall MHC profile when MHC settings change
// Only acts if MHC is enabled and a profile is already installed for the given mode
MhcRegenResult RegenerateMhcIfActive(int monitorIndex, bool isHDR) {
    // Snapshot under lock (see GenerateAndInstallMhcProfile — reachable off the GUI thread).
    MHCSettings mhcCopy;
    {
        std::lock_guard<std::mutex> lock(g_monitorSettingsMutex);
        if (monitorIndex < 0 || monitorIndex >= (int)g_gui.monitorSettings.size()) return MhcRegenResult::NoProfile;
        mhcCopy = isHDR ? g_gui.monitorSettings[monitorIndex].hdrMHC
                        : g_gui.monitorSettings[monitorIndex].sdrMHC;
    }
    // Only require a profile name — editing inline corrections re-enables MHC automatically.
    // An existing profileName means Apply was run at some point and a profile file exists.
    if (mhcCopy.profileName.empty()) return MhcRegenResult::NoProfile;
    if (!IsMHC2ApiAvailable()) return MhcRegenResult::Failed;

    // Recompute the active permutation (corrections or stage bypasses may have changed) and bake that variant.
    const uint8_t perm = ComputeMhcPermutation(mhcCopy, isHDR, monitorIndex);
    MHC2ProfileParams params;
    if (!BuildMHC2ParamsForPerm(mhcCopy, isHDR, monitorIndex, perm, params)) {
        std::cerr << "[MHC] monitor " << monitorIndex << (isHDR ? " HDR" : " SDR")
                  << ": source file unreadable, keeping the installed profile" << std::endl;
        return MhcRegenResult::Failed;   // matrixRebakePending stays set: retried once the file is back
    }

    if (!ReplaceInstalledMhcProfile(monitorIndex, isHDR, mhcCopy, params, perm))
        return MhcRegenResult::Failed;

    // Whatever this was asked for, the installed profile now carries the current matrix maths.
    {
        std::lock_guard<std::mutex> lock(g_monitorSettingsMutex);
        if (monitorIndex >= 0 && monitorIndex < (int)g_gui.monitorSettings.size()) {
            auto& m = isHDR ? g_gui.monitorSettings[monitorIndex].hdrMHC : g_gui.monitorSettings[monitorIndex].sdrMHC;
            m.matrixRebakePending = false;
        }
    }
    return MhcRegenResult::Installed;
}

MhcRegenResult RegenerateMissingMhcProfile(int monitorIndex, bool isHDR, const std::wstring& missingName,
                                           bool& busy) {
    busy = false;
    // The processing thread's startup maintenance deletes profile files its settings snapshot does not
    // name — never install a fresh one under it (same guard as the matrix / desktop-gamma re-bakes).
    std::unique_lock<std::mutex> maintenance(g_mhcMaintenanceMutex, std::try_to_lock);
    if (!maintenance.owns_lock()) { busy = true; return MhcRegenResult::Failed; }

    MHCSettings mhcCopy;
    {
        std::lock_guard<std::mutex> lock(g_monitorSettingsMutex);
        if (monitorIndex < 0 || monitorIndex >= (int)g_gui.monitorSettings.size()) return MhcRegenResult::NoProfile;
        mhcCopy = isHDR ? g_gui.monitorSettings[monitorIndex].hdrMHC : g_gui.monitorSettings[monitorIndex].sdrMHC;
    }
    // Only the profile that was reported missing, and only while it still is: a swap or a re-bake since
    // the report already put a profile in place.
    if (!mhcCopy.enabled || mhcCopy.profileName.empty() || mhcCopy.profileName != missingName)
        return MhcRegenResult::NoProfile;
    wchar_t sysDir[MAX_PATH];
    GetSystemDirectory(sysDir, MAX_PATH);
    const std::wstring path = std::wstring(sysDir) + L"\\spool\\drivers\\color\\" + missingName;
    if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) return MhcRegenResult::NoProfile;
    if (!IsMHC2ApiAvailable()) return MhcRegenResult::Failed;

    // As it was: the ACTIVE permutation (a whitelist DG-off or a hotkey-stripped variant stays that variant).
    MHC2ProfileParams params;
    if (!BuildMHC2ParamsForPerm(mhcCopy, isHDR, monitorIndex, mhcCopy.activePerm, params))
        return MhcRegenResult::Failed;
    return ReplaceInstalledMhcProfile(monitorIndex, isHDR, mhcCopy, params, mhcCopy.activePerm)
               ? MhcRegenResult::Installed : MhcRegenResult::Failed;
}

bool AnyMhcMatrixRebakePending() {
    std::lock_guard<std::mutex> lock(g_monitorSettingsMutex);
    for (const auto& ms : g_gui.monitorSettings)
        if (ms.sdrMHC.matrixRebakePending || ms.hdrMHC.matrixRebakePending) return true;
    return false;
}

bool RebakePendingMhcProfiles() {
    bool any = false;
    int numMonitors = 0;
    {
        std::lock_guard<std::mutex> lock(g_monitorSettingsMutex);
        numMonitors = (int)g_gui.monitorSettings.size();
    }
    for (int i = 0; i < numMonitors; i++) {
        for (bool isHDR : { false, true }) {
            bool pending = false;
            {
                std::lock_guard<std::mutex> lock(g_monitorSettingsMutex);
                if (i >= (int)g_gui.monitorSettings.size()) break;
                const auto& m = isHDR ? g_gui.monitorSettings[i].hdrMHC : g_gui.monitorSettings[i].sdrMHC;
                // A named but switched-off profile is out of scanout (an identity stands in): a re-bake would
                // install it and switch it on. It stays owed (saved as the old revision) until it is on again.
                pending = m.matrixRebakePending && m.enabled;
            }
            if (!pending) continue;
            // Same guard as the desktop-gamma re-bake: never install a fresh profile under the processing
            // thread's startup maintenance (it deletes files its settings snapshot does not name).
            std::unique_lock<std::mutex> maintenance(g_mhcMaintenanceMutex, std::try_to_lock);
            if (!maintenance.owns_lock()) return false;
            std::wcout << L"[MHC] Monitor " << i << (isHDR ? L" HDR" : L" SDR")
                       << L": re-baking the profile with the current matrix maths" << std::endl;
            if (RegenerateMhcIfActive(i, isHDR) != MhcRegenResult::Failed) {
                std::lock_guard<std::mutex> lock(g_monitorSettingsMutex);
                if (i < (int)g_gui.monitorSettings.size()) {
                    auto& m = isHDR ? g_gui.monitorSettings[i].hdrMHC : g_gui.monitorSettings[i].sdrMHC;
                    m.matrixRebakePending = false;   // also when there was nothing to regenerate
                }
            }   // a failed re-bake stays pending (saved as the old revision): retried on a later start
            any = true;
        }
    }
    if (any) SaveSettings();
    return true;
}

// ============================================================================
// SECTION: Desktop Gamma reference white (Windows SDR white level)
// ============================================================================

bool SameSdrWhiteNits(float a, float b) {
    return std::fabs(a - b) < 0.01f;
}

bool HdrMhcSdrWhiteStale(const MHCSettings& mhc, float liveNits) {
    if (!SameSdrWhiteNits(mhc.dgSdrWhiteNits, liveNits)) return true;
    return mhc.enabled && !mhc.profileName.empty() && !MhcPermDgBakedAt(mhc, mhc.activePerm, liveNits);
}

bool RebakeHdrMhcForSdrWhite(int monitorIndex, float sdrWhiteNits, bool* rebakeFailed) {
    if (rebakeFailed) *rebakeFailed = false;
    if (!IsValidSdrWhiteNits(sdrWhiteNits)) return false;
    float oldNits = 0.0f;
    bool rebake = false;
    int dropped = 0;
    MHCSettings mhcCopy;
    {
        std::lock_guard<std::mutex> lock(g_monitorSettingsMutex);
        if (monitorIndex < 0 || monitorIndex >= (int)g_gui.monitorSettings.size()) return false;
        auto& mhc = g_gui.monitorSettings[monitorIndex].hdrMHC;
        // The ACTIVE permutation decides, not the settings: a whitelist / hotkey may have swapped DG out for
        // now, and an edit session may have stripped another bit. Re-bake exactly what is on screen, when its
        // DG was baked under another level.
        rebake = mhc.enabled && !mhc.profileName.empty() && !MhcPermDgBakedAt(mhc, mhc.activePerm, sdrWhiteNits);
        if (SameSdrWhiteNits(mhc.dgSdrWhiteNits, sdrWhiteNits) && !rebake) return false;
        oldNits = mhc.dgSdrWhiteNits;
        mhc.dgSdrWhiteNits = sdrWhiteNits;
        // Cached variants whose DG was baked under another level are stale: forget them, so the next swap to
        // one regenerates it. Their files stay for the startup orphan cleanup: deleting one could pull it from
        // under a permutation swap on another thread that has already read its name.
        for (int k = 0; k < MHCSettings::PERM_COUNT; k++) {
            if (k == (int)mhc.activePerm || mhc.permNames[k].empty() || MhcPermDgBakedAt(mhc, k, sdrWhiteNits))
                continue;
            mhc.permNames[k].clear();
            mhc.permPaths[k].clear();
            mhc.permTrimStamp[k].clear();
            dropped++;
        }
        // The refresh-trim stash likewise (by name: the files go to the orphan cleanup).
        const size_t stashed = mhc.trimStash.size();
        mhc.trimStash.erase(std::remove_if(mhc.trimStash.begin(), mhc.trimStash.end(),
                                           [&](const MHCSettings::TrimStashEntry& e) {
                                               return (e.perm & MHCSettings::PERM_DG) && e.dgWhiteNits != 0.0f &&
                                                      !SameSdrWhiteNits(e.dgWhiteNits, sdrWhiteNits) &&
                                                      e.name != mhc.profileName;
                                           }),
                            mhc.trimStash.end());
        dropped += (int)(stashed - mhc.trimStash.size());
        if (rebake) mhcCopy = mhc;
    }
    std::cout << "[Desktop gamma] monitor " << monitorIndex << ": SDR white level " << oldNits << " -> "
              << sdrWhiteNits << " nits" << (rebake ? ", re-baking the HDR MHC profile" : "");
    if (dropped > 0) std::cout << ", " << dropped << " stale cached DG variant(s) dropped";
    std::cout << std::endl;
    if (rebake) {
        MHC2ProfileParams params;
        if (!BuildMHC2ParamsForPerm(mhcCopy, /*isHDR=*/true, monitorIndex, mhcCopy.activePerm, params) ||
            !IsMHC2ApiAvailable() ||
            !ReplaceInstalledMhcProfile(monitorIndex, true, mhcCopy, params, mhcCopy.activePerm)) {
            // The installed profile keeps its old stamp, so it stays recognisably stale; the caller backs off.
            if (rebakeFailed) *rebakeFailed = true;
            std::cerr << "[Desktop gamma] monitor " << monitorIndex << ": re-bake failed" << std::endl;
        }
    }
    return true;
}

bool SdrWhiteRebakeBackoff::Allowed(int monitor, float level, Clock::time_point now) const {
    auto it = entries.find(monitor);
    if (it == entries.end() || !SameSdrWhiteNits(it->second.level, level)) return true;
    return now >= it->second.retryAt;
}

void SdrWhiteRebakeBackoff::Failed(int monitor, float level, Clock::time_point now) {
    Entry& e = entries[monitor];
    if (e.failures == 0 || !SameSdrWhiteNits(e.level, level)) { e.level = level; e.failures = 0; }
    e.failures++;
    e.retryAt = now + kFirstDelay * (1 << (std::min)(e.failures - 1, kMaxDoublings));
}

void SdrWhiteRebakeBackoff::Succeeded(int monitor) { entries.erase(monitor); }

void SdrWhiteRebakeBackoff::Clear() { entries.clear(); }

SdrWhiteFollowPlan PlanSdrWhiteFollow(bool mhcStale, bool ctxStale, bool inHdr, bool sessionHold,
                                      bool dialogOpen, bool backoffAllows) {
    SdrWhiteFollowPlan plan;
    // Outside HDR the level is not desktop gamma's reference: the last HDR-mode value stays in force.
    if ((!mhcStale && !ctxStale) || !inHdr) return plan;
    // Never mid-session: a calibration or a live grayscale edit measures through the installed stack.
    if (sessionHold) { plan.pendingReason = "calibration"; return plan; }
    plan.updateShader = ctxStale;
    if (!mhcStale) return plan;
    if (dialogOpen) plan.pendingReason = "mhc_dialog_open";        // a dialog holds a reference into the settings
    else if (!backoffAllows) plan.pendingReason = "retry_backoff"; // the last re-bake at this level failed
    else plan.rebakeMhc = true;
    return plan;
}

// GUI-thread state: the backoff and the last published pending set (read by calibration.status on the pipe
// thread, hence its own mutex).
static SdrWhiteRebakeBackoff s_sdrWhiteBackoff;
static std::mutex s_sdrWhitePendingMutex;
static std::vector<DesktopGammaSdrWhitePending> s_sdrWhitePending;

std::vector<DesktopGammaSdrWhitePending> GetDesktopGammaSdrWhitePending() {
    std::lock_guard<std::mutex> lk(s_sdrWhitePendingMutex);
    return s_sdrWhitePending;
}

void ResetDesktopGammaSdrWhiteBackoff() {
    s_sdrWhiteBackoff.Clear();
}

void RefreshDesktopGammaSdrWhite(const char* reason) {
    const bool sessionHold = IsCalibrationOrLiveEditActive();
    const auto now = SdrWhiteRebakeBackoff::Clock::now();
    std::vector<DesktopGammaSdrWhitePending> pending;
    bool settingsChanged = false;
    bool maintenanceBusy = false;
    for (int i = 0; i < (int)g_gui.monitors.size(); i++) {
        HMONITOR hmon = g_gui.monitors[i];
        DisplayInfo di;
        float nits = 0.0f;
        if (!hmon || !ResolveDisplayInfoForHMonitor(hmon, di) || !QuerySdrWhiteLevelNits(di, nits)) continue;

        // Anything to follow? Checked first, so the steady state costs one DisplayConfig query per monitor.
        bool mhcStale = false;
        float recordedNits = 0.0f, bakedNits = 0.0f;
        {
            std::lock_guard<std::mutex> lock(g_monitorSettingsMutex);
            if (i < (int)g_gui.monitorSettings.size()) {
                const MHCSettings& m = g_gui.monitorSettings[i].hdrMHC;
                mhcStale = HdrMhcSdrWhiteStale(m, nits);
                recordedNits = m.dgSdrWhiteNits;
                if (m.enabled && !m.profileName.empty() && (m.activePerm & MHCSettings::PERM_DG))
                    bakedNits = m.permDgWhiteNits[m.activePerm];
            }
        }
        bool ctxStale = false;
        {
            std::lock_guard<std::mutex> lk(g_monitorsMutex);
            for (const auto& ctx : g_monitors)
                if (ctx.index == i && !SameSdrWhiteNits(ctx.sdrWhiteNits.load(), nits)) ctxStale = true;
        }
        if (!mhcStale && !ctxStale) { s_sdrWhiteBackoff.Succeeded(i); continue; }

        const SdrWhiteFollowPlan plan = PlanSdrWhiteFollow(
            mhcStale, ctxStale, IsDisplayInHdrMode(di, hmon), sessionHold,
            g_mhcEditDialogOpen.load(), s_sdrWhiteBackoff.Allowed(i, nits, now));
        const char* waiting = plan.pendingReason;

        if (plan.updateShader) {
            std::lock_guard<std::mutex> lk(g_monitorsMutex);
            for (auto& ctx : g_monitors) {
                if (ctx.index != i) continue;
                ctx.sdrWhiteNits.store(nits);       // the render thread re-dirties its constant buffer on the change
                ctx.redrawRequested = true;          // a static desktop delivers no new frame to carry it
            }
        }
        if (plan.rebakeMhc) {
            // The processing thread's startup maintenance deletes profile files its settings snapshot doesn't
            // name: never install a fresh profile under it. Retried shortly.
            std::unique_lock<std::mutex> maintenance(g_mhcMaintenanceMutex, std::try_to_lock);
            if (!maintenance.owns_lock()) {
                maintenanceBusy = true;
                waiting = "mhc_maintenance";
            } else {
                bool failed = false;
                if (RebakeHdrMhcForSdrWhite(i, nits, &failed)) {
                    settingsChanged = true;
                    recordedNits = nits;
                }
                if (failed) {
                    s_sdrWhiteBackoff.Failed(i, nits, now);   // remove/re-associate flickers: never every tick
                    waiting = "retry_backoff";
                } else {
                    s_sdrWhiteBackoff.Succeeded(i);
                }
            }
        }
        if (waiting) pending.push_back({ i, nits, recordedNits, bakedNits, waiting });
    }

    // Publish for calibration.status; log only when the waiting set changes (the checks repeat).
    bool pendingChanged = false;
    {
        std::lock_guard<std::mutex> lk(s_sdrWhitePendingMutex);
        pendingChanged = pending.size() != s_sdrWhitePending.size();
        for (size_t k = 0; !pendingChanged && k < pending.size(); k++) {
            const auto& a = pending[k];
            const auto& b = s_sdrWhitePending[k];
            pendingChanged = a.monitor != b.monitor || std::strcmp(a.reason, b.reason) != 0
                          || !SameSdrWhiteNits(a.liveNits, b.liveNits);
        }
        s_sdrWhitePending = pending;
    }
    if (pendingChanged) {
        for (const auto& w : pending)
            std::cout << "[Desktop gamma] monitor " << w.monitor << ": SDR white " << w.liveNits
                      << " nits waiting (" << w.reason << ", " << reason << ")" << std::endl;
        if (pending.empty()) std::cout << "[Desktop gamma] nothing waiting (" << reason << ")" << std::endl;
    }
    if (settingsChanged) {
        std::cout << "[Desktop gamma] SDR white level followed (" << reason << ")" << std::endl;
        SaveSettings();
    }
    if (maintenanceBusy && g_gui.hwndMain)
        SetTimer(g_gui.hwndMain, SDR_WHITE_CHECK_TIMER_ID, SDR_WHITE_CHECK_DEBOUNCE_MS, nullptr);
}
