// DesktopLUT - src/dwm_diagnostics.cpp
// Read-only Mixed-Hz / HAGS / Compositor Clock / DWM Hook diagnostic advisor.
#include "dwm_diagnostics.h"
#include "displayconfig.h"
#include "dwm_inject.h"
#include "globals.h"

#include <windows.h>
#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdio>

namespace {

int ReadHklmDwordOrNeg1(const wchar_t* subkey, const wchar_t* valueName) {
    HKEY hKey = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, subkey, 0, KEY_QUERY_VALUE, &hKey) != ERROR_SUCCESS)
        return -1;
    DWORD type = 0, val = 0, cb = sizeof(val);
    const LONG rc = RegQueryValueExW(hKey, valueName, nullptr, &type, reinterpret_cast<LPBYTE>(&val), &cb);
    RegCloseKey(hKey);
    if (rc != ERROR_SUCCESS || type != REG_DWORD || cb != sizeof(val)) return -1;
    // -1 (and every negative) means "absent / unreadable". A present DWORD of 0x80000000 or more would read as a
    // negative int through the cast (0xFFFFFFFF as exactly -1 = "absent"), so it saturates at INT_MAX: still
    // "present, and none of the small values anything here tests for".
    if (val >= 0x80000000u) return INT_MAX;
    return static_cast<int>(val);
}

std::string WideToUtf8Simple(const std::wstring& w) {
    if (w.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), (int)w.size(), out.data(), n, nullptr, nullptr);
    return out;
}

std::string FmtHz(double hz) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.2f Hz", hz);
    return std::string(buf);
}

}  // namespace

DwmDiagnosticReport AnalyzeDwmDiagnostics(const DwmDiagnosticInput& in) {
    DwmDiagnosticReport rep;
    rep.input = in;

    double minHz = 0.0, maxHz = 0.0;
    double primaryHz = 0.0;
    auto effectiveHz = [](const DwmDiagMonitor& m) -> double {
        if (m.refreshNum > 0u && m.refreshDen > 0u) return (double)m.refreshNum / (double)m.refreshDen;
        return m.refreshHz;
    };
    for (const auto& m : in.monitors) {
        const double hz = effectiveHz(m);
        if (!(hz > 1.0) || !std::isfinite(hz)) continue;
        if (minHz == 0.0 || hz < minHz) minHz = hz;
        if (hz > maxHz) maxHz = hz;
        if (m.isPrimary) primaryHz = hz;
    }
    rep.minRefreshHz = minHz;
    rep.maxRefreshHz = maxHz;
    rep.mixedRefreshRates = (minHz > 0.0 && (maxHz - minHz) > 0.02);

    if (rep.mixedRefreshRates) {
        // Check EVERY connected display against the active compositor clock reference (catching non-integer
        // middle monitors such as 60 + 144 + 240 Hz or 60 + 180 + 240 Hz, as well as fractional drift).
        const double refHz = (in.compositorClockPolicy == 0 && primaryHz > 1.0) ? primaryHz : maxHz;
        double worstRelErr = 0.0;
        double worstHz = minHz;
        for (const auto& m : in.monitors) {
            const double hz = effectiveHz(m);
            if (!(hz > 1.0) || !std::isfinite(hz)) continue;
            const double ratio = (refHz >= hz) ? (refHz / hz) : (hz / refHz);
            const double nearest = std::round(ratio);
            const double relErr = (nearest > 0.0) ? std::fabs(ratio - nearest) / nearest : 1.0;
            if (relErr > worstRelErr) {
                worstRelErr = relErr;
                worstHz = hz;
            }
        }
        // >0.5% relative error = audible/visible beat judder (e.g. 60/118, 60/144, 180/240).
        // 0.05%..0.5% = subtle fractional NTSC/integer drift (e.g. 59.94 vs 120.00 -> ~1 beat every 8.3 s).
        // <=0.05% = clean integer multiple (e.g. 59.94/119.88 or 60.00/120.00/240.00).
        rep.nonIntegerRefreshRatio = (worstRelErr > 0.0005);

        if (worstRelErr > 0.005) {
            DwmDiagnosticItem it;
            it.severity = "warn";
            it.code = "mixed_hz_non_integer";
            it.summary = "Mixed refresh rates have a non-integer ratio against compositor clock (" + FmtHz(worstHz) + " vs " + FmtHz(refHz) + ")";
            it.recommendation = "Set every active display to an integer divisor of the fastest refresh rate (e.g. 60/120 Hz or 60/120/240 Hz) to eliminate DWM compositor-clock beat judder.";
            rep.items.push_back(std::move(it));
        } else if (worstRelErr > 0.0005) {
            DwmDiagnosticItem it;
            it.severity = "info";
            it.code = "mixed_hz_fractional_drift";
            it.summary = "Minor fractional refresh drift between displays (" + FmtHz(worstHz) + " vs " + FmtHz(refHz) + ")";
            it.recommendation = "Match fractional/integer families (e.g. 59.94 + 119.88 Hz or 60.00 + 120.00 Hz) if periodic ~8-second cadence micro-hitches are visible.";
            rep.items.push_back(std::move(it));
        } else {
            DwmDiagnosticItem it;
            it.severity = "info";
            it.code = "mixed_hz_integer_ok";
            it.summary = "Mixed refresh rates form clean integer multiples (" + FmtHz(minHz) + " .. " + FmtHz(maxHz) + ")";
            it.recommendation = "No refresh-ratio adjustment needed.";
            rep.items.push_back(std::move(it));
        }

        if (in.compositorClockPolicy == 0 && primaryHz > 0.0 && (maxHz - primaryHz) > 0.5) {
            DwmDiagnosticItem it;
            it.severity = "warn";
            it.code = "compositor_clock_primary_slower";
            it.summary = "Registry sets CompositorClockPolicy=0 while the primary monitor is slower (" + FmtHz(primaryHz) + " < " + FmtHz(maxHz) + ")";
            it.recommendation = "CompositorClockPolicy=0 is an undocumented DWM registry policy that may clock DWM to the slower primary monitor. Remove it or set it to 1 (default) unless explicitly testing.";
            rep.items.push_back(std::move(it));
        }
    }

    if (in.hwSchMode == 2 && in.hookActive) {
        DwmDiagnosticItem it;
        it.severity = "info";
        it.code = "hags_composed_pacing";
        it.summary = "Hardware-Accelerated GPU Scheduling (HAGS) registry setting is enabled (HwSchMode=2) while DWM hook is active";
        it.recommendation = in.selectiveIFlipEnabled
            ? "Selective iFlip is enabled; uncalibrated/VRR-whitelisted displays bypass DWM composition. Under HAGS, OS-level WDDM flip-queue pacing jitter can occur on composed windows even with the hook inert."
            : "Under HAGS, OS-level WDDM flip-queue pacing jitter can occur on composed windows (not a hook defect), and global composition prevents fullscreen VRR. Consider DwmHookSelectiveIFlip=1 or disabling DWM Hook when gaming.";
        rep.items.push_back(std::move(it));
    }

    if (in.regOverlayTestMode == 5 || in.regDisableIndependentFlip == 1) {
        DwmDiagnosticItem it;
        it.severity = "warn";
        it.code = "dwm_registry_overrides";
        it.summary = "HKLM\\SOFTWARE\\Microsoft\\Windows\\Dwm permanently overrides OverlayTestMode or DisableIndependentFlip";
        it.recommendation = "Remove persistent OverlayTestMode=5 / DisableIndependentFlip=1 registry values if you want MPO and Independent Flip / VRR outside DesktopLUT.";
        rep.items.push_back(std::move(it));
    }

    if (in.sdrGammaSplicedThisDwm) {
        DwmDiagnosticItem it;
        it.severity = "info";
        it.code = "sdr_gamma_splice_active";
        it.summary = "Per-surface SDR Gamma 2.2 (BoostSDRLuminance) is spliced into the active dwm.exe shader cache";
        it.recommendation = "MHC Desktop Gamma is automatically interlocked off to prevent double-gamma. Restart dwm.exe (or sign out/in) to revert the cached DWM shader module.";
        rep.items.push_back(std::move(it));
    }

    for (const auto& m : in.monitors) {
        if (m.hookBypassSuspected) {
            DwmDiagnosticItem it;
            it.severity = "warn";
            it.code = "hook_bypass_suspected";
            it.summary = "DWM hook bypass suspected on display \"" + m.name + "\"";
            it.recommendation = "Verify no DRM-protected / hardware-overlay plane or fullscreen iFlip app is bypassing DWM composition if color correction is expected on this monitor.";
            rep.items.push_back(std::move(it));
        }
    }

    return rep;
}

DwmDiagnosticReport CollectDwmDiagnostics(const std::vector<std::pair<int, int>>* bypassPositions) {
    DwmDiagnosticInput in;
    in.hwSchMode = ReadHklmDwordOrNeg1(L"SYSTEM\\CurrentControlSet\\Control\\GraphicsDrivers", L"HwSchMode");
    in.compositorClockPolicy = ReadHklmDwordOrNeg1(L"SOFTWARE\\Microsoft\\Windows\\Dwm", L"CompositorClockPolicy");
    in.parallelModePolicy = ReadHklmDwordOrNeg1(L"SOFTWARE\\Microsoft\\Windows\\Dwm", L"ParallelModePolicy");
    in.regOverlayTestMode = ReadHklmDwordOrNeg1(L"SOFTWARE\\Microsoft\\Windows\\Dwm", L"OverlayTestMode");
    in.regDisableIndependentFlip = ReadHklmDwordOrNeg1(L"SOFTWARE\\Microsoft\\Windows\\Dwm", L"DisableIndependentFlip");

    in.hookModeEnabled = g_dwmHookMode.load();
    in.hookActive = IsDwmHookActive();
    in.selectiveIFlipEnabled = g_dwmHookSelectiveIFlip.load();
    in.sdrGammaSplicedThisDwm = IsDwmSdrGammaSplicedForCurrentDwm();
    in.hwLutSinkEnabled = g_hwLutSinkEnabled.load();

    // Collect connected displays & their exact rational refresh rates (DisplayConfig first, DEVMODE fallback).
    for (DWORD i = 0; i < 32; i++) {
        DISPLAY_DEVICEW dd = {};
        dd.cb = sizeof(dd);
        if (!EnumDisplayDevicesW(nullptr, i, &dd, 0)) break;
        if ((dd.StateFlags & DISPLAY_DEVICE_ATTACHED_TO_DESKTOP) == 0) continue;

        DEVMODEW dm = {};
        dm.dmSize = sizeof(dm);
        if (!EnumDisplaySettingsW(dd.DeviceName, ENUM_CURRENT_SETTINGS, &dm)) continue;

        DwmDiagMonitor m;
        m.name = WideToUtf8Simple(dd.DeviceName);
        m.left = (int)dm.dmPosition.x;
        m.top = (int)dm.dmPosition.y;
        m.width = (int)dm.dmPelsWidth;
        m.height = (int)dm.dmPelsHeight;
        m.refreshHz = (double)dm.dmDisplayFrequency;
        m.isPrimary = (dd.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE) != 0;

        if (bypassPositions) {
            for (const auto& pos : *bypassPositions) {
                if (pos.first == m.left && pos.second == m.top) {
                    m.hookBypassSuspected = true;
                    break;
                }
            }
        }

        // Match DisplayInfo for exact rational Hz and HDR state if available.
        POINT pt = { dm.dmPosition.x + 1, dm.dmPosition.y + 1 };
        HMONITOR hMon = MonitorFromPoint(pt, MONITOR_DEFAULTTONULL);
        DisplayInfo di;
        if (hMon && ResolveDisplayInfoForHMonitor(hMon, di)) {
            if (!di.name.empty()) m.name = WideToUtf8Simple(di.name);
            UINT32 num = 0, den = 0;
            if (QueryDisplayRefreshRate(di, num, den) && den > 0) {
                m.refreshNum = num;
                m.refreshDen = den;
                m.refreshHz = (double)num / (double)den;
            }
            bool hdrOn = false;
            if (GetDisplayHdrState(di, hdrOn)) m.isHdr = hdrOn;
        }
        in.monitors.push_back(std::move(m));
    }

    return AnalyzeDwmDiagnostics(in);
}
