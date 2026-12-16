// DesktopLUT - processing.cpp
// Processing thread management

#include "processing.h"
#include "windows_tonemap.h"
#include "mhc_fallback.h"
#include "mhc_preview.h"   // MhcEditorNeedsOverlay
#include "globals.h"
#include "lut.h"
#include "fald.h"
#include "color.h"
#include "render.h"
#include "framepacer.h"
#include "capture.h"
#include "osd.h"
#include "analysis.h"
#include "settings.h"
#include "gui.h"
#include "gpu.h"
#include "displayconfig.h"
#include "mhc.h"
#include "gui_mhc.h"
#include "whitelist.h"
#include "dwm_inject.h"
#include "dwm_etw_monitor.h"
#include "desktoplut_ipc_server.h" // IsCalibrationSessionActive
#include "dwmcore_scan.h"
#include "fald_core_status.h"   // FaldCoreGovLayersStopped
#include "actions/notify.h"
#include <objbase.h>
#include <chrono>
#include <iostream>
#include <map>
#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

// Monitor enumeration callback
BOOL CALLBACK MonitorEnumProc(HMONITOR hMonitor, HDC, LPRECT, LPARAM lParam) {
    auto* data = reinterpret_cast<std::vector<HMONITOR>*>(lParam);
    data->push_back(hMonitor);
    return TRUE;
}

ColorCorrectionData ConvertColorCorrection(const ColorCorrectionSettings& src, bool isHDR) {
    ColorCorrectionData dst;
    dst.primariesEnabled = src.primariesEnabled;
    dst.primariesPreset = src.primariesPreset;
    dst.fald = src.fald;
    dst.customPrimaries.Rx = src.customPrimaries.Rx;
    dst.customPrimaries.Ry = src.customPrimaries.Ry;
    dst.customPrimaries.Gx = src.customPrimaries.Gx;
    dst.customPrimaries.Gy = src.customPrimaries.Gy;
    dst.customPrimaries.Bx = src.customPrimaries.Bx;
    dst.customPrimaries.By = src.customPrimaries.By;
    dst.customPrimaries.Wx = src.customPrimaries.Wx;
    dst.customPrimaries.Wy = src.customPrimaries.Wy;

    // === Gamut mapping matrix (primaries only, D65 white for both sides) ===
    if (src.primariesEnabled) {
        const DisplayPrimaries& userPrimRef = (src.primariesPreset == g_numPresetPrimaries - 1)
            ? src.customPrimaries : g_presetPrimaries[src.primariesPreset];

        // Content space primaries
        const auto& contentPrim = isHDR ? g_presetPrimaries[3] : g_presetPrimaries[0];

        // Source: content space + D65 white
        DisplayPrimariesData srcPrim = { contentPrim.Rx, contentPrim.Ry,
                                         contentPrim.Gx, contentPrim.Gy,
                                         contentPrim.Bx, contentPrim.By,
                                         0.3127f, 0.3290f };  // D65

        // Target: display primaries + D65 white (pure gamut mapping, no white shift)
        DisplayPrimariesData tgtPrim = { userPrimRef.Rx, userPrimRef.Ry,
                                         userPrimRef.Gx, userPrimRef.Gy,
                                         userPrimRef.Bx, userPrimRef.By,
                                         0.3127f, 0.3290f };  // D65

        CalculatePrimariesMatrix(srcPrim, tgtPrim, dst.primariesMatrix);
    } else {
        // Identity matrix (no gamut mapping)
        dst.primariesMatrix[0] = 1; dst.primariesMatrix[1] = 0; dst.primariesMatrix[2] = 0;
        dst.primariesMatrix[3] = 0; dst.primariesMatrix[4] = 1; dst.primariesMatrix[5] = 0;
        dst.primariesMatrix[6] = 0; dst.primariesMatrix[7] = 0; dst.primariesMatrix[8] = 1;
    }

    // === White balance gains (von Kries diagonal, independent of primaries) ===
    // Compute RGB gains that shift D65 → target white in content space
    // gains = contentXYZtoRGB * targetWhiteXYZ
    {
        float Wx = src.customPrimaries.Wx;
        float Wy = src.customPrimaries.Wy;
        if (Wy < 1e-6f) Wy = 1e-6f;
        bool isD65 = (fabs(Wx - 0.3127f) < 0.001f && fabs(Wy - 0.3290f) < 0.001f);
        if (isD65) {
            dst.whiteBalanceGains[0] = 1.0f;
            dst.whiteBalanceGains[1] = 1.0f;
            dst.whiteBalanceGains[2] = 1.0f;
        } else {
            // Target white in XYZ (Y=1)
            float tX = Wx / Wy;
            float tY = 1.0f;
            float tZ = (1.0f - Wx - Wy) / Wy;
            // Content space XYZ-to-RGB matrix (sRGB for SDR, Rec.2020 for HDR)
            // sRGB XYZ→RGB (IEC 61966-2-1)
            const float srgbXYZtoRGB[9] = {
                 3.2404542f, -1.5371385f, -0.4985314f,
                -0.9692660f,  1.8760108f,  0.0415560f,
                 0.0556434f, -0.2040259f,  1.0572252f
            };
            // Rec.2020 XYZ→RGB
            const float rec2020XYZtoRGB[9] = {
                 1.7166512f, -0.3556708f, -0.2533663f,
                -0.6666844f,  1.6164812f,  0.0157685f,
                 0.0176399f, -0.0427706f,  0.9421031f
            };
            const float* m = isHDR ? rec2020XYZtoRGB : srgbXYZtoRGB;
            dst.whiteBalanceGains[0] = m[0] * tX + m[1] * tY + m[2] * tZ;
            dst.whiteBalanceGains[1] = m[3] * tX + m[4] * tY + m[5] * tZ;
            dst.whiteBalanceGains[2] = m[6] * tX + m[7] * tY + m[8] * tZ;
        }
    }

    // Copy grayscale settings
    dst.grayscale.enabled = src.grayscale.enabled;
    dst.grayscale.pointCount = src.grayscale.pointCount;
    dst.grayscale.peakNits = src.grayscale.peakNits;
    dst.grayscale.use24Gamma = src.grayscale.use24Gamma;
    // Defensive: ensure pointCount is valid to prevent division by zero
    if (dst.grayscale.pointCount < 2) dst.grayscale.pointCount = 20;
    for (int i = 0; i < 32; i++) {
        if (i < (int)src.grayscale.points.size()) {
            dst.grayscale.points[i] = src.grayscale.points[i];
        } else {
            // Square root distribution fallback: output = input = (i/(N-1))^2
            float t = (float)i / (float)(dst.grayscale.pointCount - 1);
            dst.grayscale.points[i] = t * t;
        }
        // Compute per-channel final values from base * deviation
        float base = dst.grayscale.points[i];
        float devR = (i < (int)src.grayscale.rgbDeviations[0].size()) ? src.grayscale.rgbDeviations[0][i] : 1.0f;
        float devG = (i < (int)src.grayscale.rgbDeviations[1].size()) ? src.grayscale.rgbDeviations[1][i] : 1.0f;
        float devB = (i < (int)src.grayscale.rgbDeviations[2].size()) ? src.grayscale.rgbDeviations[2][i] : 1.0f;
        dst.grayscale.pointsR[i] = base * devR;
        dst.grayscale.pointsG[i] = base * devG;
        dst.grayscale.pointsB[i] = base * devB;
    }

    // Copy tonemapping settings
    dst.tonemap.enabled = src.tonemap.enabled;
    dst.tonemap.dynamicPeak = src.tonemap.dynamicPeak;
    dst.tonemap.curve = src.tonemap.curve;
    dst.tonemap.sourcePeakNits = src.tonemap.sourcePeakNits;
    dst.tonemap.targetPeakNits = src.tonemap.targetPeakNits;

    return dst;
}

// TOPMOST reassert helper thread — runs at low priority to avoid impacting
// the MMCSS render loop. Periodically calls SetWindowPos(HWND_TOPMOST) for
// all overlay windows, either on-demand (event signaled) or every 30 seconds.
// Bumped whenever a Stop abandons a processing thread it could not join (RememberAbandonedThread). Each
// render thread gets the value current at its creation and leaves its loop once it differs.
static std::atomic<unsigned> g_renderLoopGen{0};

static std::thread LaunchRenderThread(std::vector<MonitorLUTConfig> configs);

static DWORD WINAPI TopmostHelperThread(LPVOID param) {
    // The generation of the render thread that owns this helper: an abandoned render thread's helper must
    // also stop when g_running is true again (hook-only mode runs on), or that thread never finishes exiting.
    const unsigned renderGen = (unsigned)(uintptr_t)param;
    auto lastReassert = std::chrono::steady_clock::now();
    while (true) {
        DWORD result = WaitForSingleObject(g_topmostEvent, 500);
        if (!g_running || g_renderLoopGen.load(std::memory_order_relaxed) != renderGen) break;

        auto now = std::chrono::steady_clock::now();
        bool doReassert = (result == WAIT_OBJECT_0) ||
            (std::chrono::duration_cast<std::chrono::milliseconds>(now - lastReassert).count() >= 30000);

        if (doReassert) {
            // Guard: suppress WM_WINDOWPOSCHANGING handler during our own reasserts
            // to prevent feedback loop (our analysis TOPMOST triggers overlay's handler
            // which re-signals this thread → rapid z-order bouncing → visible flicker)
            g_selfReassertInProgress.store(true, std::memory_order_release);

            // Batch all z-order changes atomically via DeferWindowPos to prevent
            // intermediate state where overlay is above analysis (causes brief flash).
            // This runs on the dedicated z-order thread, so snapshot the overlay hwnds
            // under g_monitorsMutex and act on the copy — never hold the lock across a
            // window call (SetWindowPos/DeferWindowPos can pump messages -> deadlock risk).
            std::vector<HWND> overlayHwnds;
            {
                std::lock_guard<std::mutex> lk(g_monitorsMutex);
                overlayHwnds.reserve(g_monitors.size());
                for (auto& ctx : g_monitors) { if (ctx.hwnd) overlayHwnds.push_back(ctx.hwnd); }
            }
            int count = (int)overlayHwnds.size();
            HWND analysisHwnd = g_analysisHwnd.load(std::memory_order_acquire);
            bool showAnalysis = analysisHwnd && g_analysisEnabled.load();
            if (showAnalysis) count++;

            HDWP hdwp = BeginDeferWindowPos(count);
            if (hdwp) {
                for (HWND h : overlayHwnds) {
                    hdwp = DeferWindowPos(hdwp, h, HWND_TOPMOST, 0, 0, 0, 0,
                        SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
                    if (!hdwp) break;
                }
                // Analysis last = highest in z-order (above overlays)
                if (hdwp && showAnalysis) {
                    hdwp = DeferWindowPos(hdwp, analysisHwnd, HWND_TOPMOST, 0, 0, 0, 0,
                        SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
                }
                if (hdwp) EndDeferWindowPos(hdwp);
            }

            g_selfReassertInProgress.store(false, std::memory_order_release);
            lastReassert = std::chrono::steady_clock::now();
        }
    }
    return 0;
}

void ProcessingThreadFunc(std::vector<MonitorLUTConfig> configs, unsigned renderGen) {
    FaldTrace("ProcessingThread: begin");
    // Initialize COM for this thread (separate apartment from GUI thread)
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    // Set DPI awareness for this thread
    SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    // Enumerate monitors
    std::vector<HMONITOR> monitors;
    EnumDisplayMonitors(nullptr, nullptr, MonitorEnumProc, reinterpret_cast<LPARAM>(&monitors));

    // Create window class for overlays
    WNDCLASSEX wc = { sizeof(WNDCLASSEX) };
    wc.lpfnWndProc = WndProc;
    wc.hInstance = GetModuleHandle(nullptr);
    wc.lpszClassName = g_windowClassName;
    RegisterClassEx(&wc);

    // Initialize D3D
    if (!InitD3D()) {
        SetStatus(L"Failed to initialize D3D11");
        ReleaseSharedD3DResources();  // Clean up any partially initialized resources
        CoUninitialize();
        PostMessage(g_gui.hwndMain, WM_PROCESSING_EXITED, 0, 0);
        return;
    }

    CheckTearingSupport();

    if (!InitDirectCompositionDevice()) {
        SetStatus(L"Failed to initialize DirectComposition");
        ReleaseSharedD3DResources();  // Clean up D3D resources
        CoUninitialize();
        PostMessage(g_gui.hwndMain, WM_PROCESSING_EXITED, 0, 0);
        return;
    }

    // Initialize Compositor Clock API for VRR-aware frame timing
    InitCompositorClock();

    // Initialize high-precision frame pacer (uses CompositorClock result for strategy selection)
    FramePacer framePacer = {};
    InitFramePacer(&framePacer);

    // LUT cache
    std::map<std::wstring, std::pair<std::vector<float>, int>> lutCache;

    for (const auto& config : configs) {
        if (config.monitorIndex >= (int)monitors.size()) continue;

        MonitorContext ctx;
        ctx.index = config.monitorIndex;
        ctx.monitor = monitors[config.monitorIndex];
        ctx.sdrLutPath = config.sdrLutPath;
        ctx.hdrLutPath = config.hdrLutPath;
        ctx.sdrColorCorrection = config.sdrColorCorrection;
        ctx.hdrColorCorrection = config.hdrColorCorrection;

        // Track which MHC corrections are active at GPU scanout (for diagnostics and live preview)
        // Shader corrections are independent — all layers stack (MHC = Layer 1, shader = Layer 3)
        {
            std::lock_guard<std::mutex> lock(g_monitorSettingsMutex);
            if (config.monitorIndex < (int)g_gui.monitorSettings.size()) {
                const auto& ms = g_gui.monitorSettings[config.monitorIndex];
                bool sdrActive = ms.sdrMHC.enabled && !ms.sdrMHC.profileName.empty();
                bool hdrActive = ms.hdrMHC.enabled && !ms.hdrMHC.profileName.empty();
                bool sdrHasGs = MhcHasGrayscale(ms.sdrMHC, false);
                bool hdrHasGs = MhcHasGrayscale(ms.hdrMHC, true);
                ctx.sdrMhcPrimariesActive = sdrActive && ms.sdrMHC.primariesEnabled;
                ctx.sdrMhcGrayscaleActive = sdrActive && sdrHasGs;
                ctx.hdrMhcPrimariesActive = hdrActive && ms.hdrMHC.primariesEnabled;
                ctx.hdrMhcGrayscaleActive = hdrActive && hdrHasGs;
            }
        }

        MONITORINFO mi = { sizeof(mi) };
        GetMonitorInfo(ctx.monitor, &mi);
        ctx.width = mi.rcMonitor.right - mi.rcMonitor.left;
        ctx.height = mi.rcMonitor.bottom - mi.rcMonitor.top;
        ctx.x = mi.rcMonitor.left;
        ctx.y = mi.rcMonitor.top;

        // Load SDR LUT (optional if color correction is enabled)
        std::vector<float> lutDataSDR;
        bool hasSDRLUT = false;
        if (!config.sdrLutPath.empty()) {
            if (lutCache.find(config.sdrLutPath) != lutCache.end()) {
                lutDataSDR = lutCache[config.sdrLutPath].first;
                ctx.lutSizeSDR = lutCache[config.sdrLutPath].second;
                hasSDRLUT = true;
            } else {
                if (LoadLUT(config.sdrLutPath, lutDataSDR, ctx.lutSizeSDR)) {
                    hasSDRLUT = true;
                    lutCache[config.sdrLutPath] = { lutDataSDR, ctx.lutSizeSDR };
                } else {
                    SetStatus(L"Failed to load SDR LUT");
                    continue;
                }
            }
        }

        // Set passthrough mode if no SDR LUT (color correction only)
        ctx.usePassthrough = !hasSDRLUT;

        // Load HDR LUT if specified
        std::vector<float> lutDataHDR;
        bool hasHDRLUT = false;
        if (!config.hdrLutPath.empty()) {
            if (lutCache.find(config.hdrLutPath) != lutCache.end()) {
                lutDataHDR = lutCache[config.hdrLutPath].first;
                ctx.lutSizeHDR = lutCache[config.hdrLutPath].second;
                hasHDRLUT = true;
            } else {
                if (LoadLUT(config.hdrLutPath, lutDataHDR, ctx.lutSizeHDR)) {
                    hasHDRLUT = true;
                    lutCache[config.hdrLutPath] = { lutDataHDR, ctx.lutSizeHDR };
                }
            }
        }

        // Create overlay window
        wchar_t windowTitle[64];
        swprintf_s(windowTitle, L"DesktopLUT_Monitor%d", ctx.index);

        ctx.hwnd = CreateWindowEx(
            WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
            g_windowClassName, windowTitle,
            WS_POPUP,
            ctx.x, ctx.y, ctx.width, ctx.height,
            nullptr, nullptr, wc.hInstance, nullptr);

        if (!ctx.hwnd) continue;

        SetWindowDisplayAffinity(ctx.hwnd, WDA_EXCLUDEFROMCAPTURE);
        // Start fully transparent - will be made opaque after first frame renders
        SetLayeredWindowAttributes(ctx.hwnd, 0, 0, LWA_ALPHA);

        if (!InitDesktopDuplication(&ctx)) {
            DestroyWindow(ctx.hwnd);
            continue;
        }
        // The mode the display is in now: a later reinit compares against it to detect an HDR / SDR switch. Left at
        // its default (SDR), the first duplication recovery of an HDR session — a forced reinit, an ACCESS_LOST
        // from a UAC prompt or a fullscreen app — read as a mode switch and removed + re-added the HDR profile.
        ctx.wasHDREnabled = ctx.isHDREnabled;

        // Set passthrough mode if no applicable LUT for current mode
        // Overlay still runs for live color corrections, desktop gamma, MHC profiles, etc.
        if (ctx.isHDREnabled) {
            ctx.usePassthrough = (ctx.lutSRV_HDR == nullptr && !hasHDRLUT);
        }

        if (!CreateSwapChain(&ctx)) {
            ReleaseMonitorD3DResources(&ctx);
            DestroyWindow(ctx.hwnd);
            continue;
        }

        if (!InitDirectComposition(&ctx)) {
            ReleaseMonitorD3DResources(&ctx);
            DestroyWindow(ctx.hwnd);
            continue;
        }

        // Create LUT textures (only if we have LUT data)
        if (hasSDRLUT) {
            if (!CreateLUTTexture(lutDataSDR, ctx.lutSizeSDR, &ctx.lutTextureSDR, &ctx.lutSRV_SDR)) {
                ReleaseMonitorD3DResources(&ctx);
                DestroyWindow(ctx.hwnd);
                continue;
            }
        }

        if (hasHDRLUT) {
            CreateLUTTexture(lutDataHDR, ctx.lutSizeHDR, &ctx.lutTextureHDR, &ctx.lutSRV_HDR);
        }

        // Compute passthrough after LUT texture creation so a failed HDR CreateLUTTexture falls back cleanly.
        ctx.usePassthrough = ctx.isHDREnabled ? (ctx.lutSRV_HDR == nullptr) : (ctx.lutSRV_SDR == nullptr);

        // Don't show window yet - render loop will show it after first frame is rendered
        {
            std::lock_guard<std::mutex> lk(g_monitorsMutex);
            g_monitors.push_back(ctx);
        }
        FaldTrace("ProcessingThread: monitor context pushed");
    }

    if (g_monitors.empty()) {
        SetStatus(L"No monitors initialized");
        CleanupFramePacer(&framePacer);
        ReleaseSharedD3DResources();  // Clean up D3D resources on early exit
        CoUninitialize();
        PostMessage(g_gui.hwndMain, WM_PROCESSING_EXITED, 0, 0);
        return;
    }

    // The MHC pass (startup hygiene once per process, a verify after that), then — still inside the maintenance
    // lock, so the orphan scan cannot delete what it installs — identity MHC profiles for monitors with desktop
    // gamma but no profile. (This is the processing thread: the candidates are read under the settings mutex,
    // and each is re-checked just before its install in case the GUI re-attached the vector.)
    RunMhcStartPass([]() {
        if (g_userDesktopGammaMode.load()) {
            std::vector<std::pair<int, int>> needIdentity;   // (index, slot)
            {
                std::lock_guard<std::mutex> lock(g_monitorSettingsMutex);
                for (int i = 0; i < (int)g_gui.monitorSettings.size(); i++) {
                    const auto& mhc = g_gui.monitorSettings[i].hdrMHC;
                    if (mhc.desktopGammaEnabled && !mhc.enabled) needIdentity.push_back({ i, g_gui.monitorSettings[i].slot });
                }
            }
            for (const auto& [i, slot] : needIdentity) {
                {
                    std::lock_guard<std::mutex> lock(g_monitorSettingsMutex);
                    if (i >= (int)g_gui.monitorSettings.size() || g_gui.monitorSettings[i].slot != slot) continue;
                }
                GenerateAndInstallMhcProfile(i, true);
            }
        }
    });

    g_mainHwnd = g_monitors[0].hwnd;
    // (The global hotkeys are the GUI thread's, on the hub window, for the whole session: act::RegisterHotkeys.)

    // Register for display power state notifications (display sleep/wake)
    RegisterDisplayPowerNotification(g_mainHwnd);

    // Create analysis overlay
    CreateAnalysisOverlay(GetModuleHandle(nullptr));

    // Start gamma whitelist polling thread (runs independently from frame timing)
    StartGammaWhitelistThread();

    SetStatus(L"Active");

    // Auto-sleep wake + TOPMOST events: created once for the process (globals.cpp) and never
    // closed — the GUI, whitelist and pipe threads SetEvent them at any time, and closing one
    // between their null-check and SetEvent signalled a recycled handle. Drop a stale signal
    // left by the previous run.
    if (g_overlayWakeEvent) ResetEvent(g_overlayWakeEvent);
    if (g_topmostEvent) ResetEvent(g_topmostEvent);

    // Start TOPMOST reassert helper thread (offloads SetWindowPos from MMCSS render thread)
    HANDLE topmostThread = CreateThread(nullptr, 0, TopmostHelperThread, (LPVOID)(uintptr_t)renderGen, 0, nullptr);

    // Initialize watchdog timestamp
    g_lastSuccessfulFrame = std::chrono::steady_clock::now();

    // Main loop
    MSG msg = {};
    // Init is done — contexts, and the MHC startup hygiene above: a live preview may engage from now on
    // (EnsureProcessingForPreview waits for this; the hygiene would undo a passthrough engaged earlier).
    if (g_renderLoopGen.load(std::memory_order_relaxed) == renderGen) g_renderLoopStarted.store(true);

    // renderGen: a Stop that gave up joining this thread (abandoned it) bumped g_renderLoopGen — if it ever
    // unblocks it must leave its loop even when g_running is true again (the hook still runs in hook mode).
    while (g_running && g_renderLoopGen.load(std::memory_order_relaxed) == renderGen) {
        g_renderLoopHeartbeat.fetch_add(1, std::memory_order_relaxed);   // liveness for the GUI-side hang check
        while (PeekMessage(&msg, nullptr, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessage(&msg);
        }

        if (g_running) {
            RenderAll(&framePacer);
            // AcquireNextFrame timeout provides CPU yielding
        }
    }

    // Stop TOPMOST helper thread. Wait while PUMPING: the helper may be inside
    // EndDeferWindowPos on this thread's overlay windows, which sends them messages and blocks
    // until this thread dispatches them — a plain blocking wait here deadlocked Stop with a
    // frozen full-screen TOPMOST overlay.
    if (g_topmostEvent) SetEvent(g_topmostEvent);
    if (topmostThread) {
        for (;;) {
            DWORD w = MsgWaitForMultipleObjects(1, &topmostThread, FALSE, INFINITE, QS_ALLINPUT);
            if (w != WAIT_OBJECT_0 + 1) break;   // helper exited (or the wait failed)
            while (PeekMessage(&msg, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessage(&msg);
            }
        }
        CloseHandle(topmostThread);
    }

    // Clean up frame pacer (MMCSS, timers, timeEndPeriod)
    CleanupFramePacer(&framePacer);

    // Abandoned (a Stop gave up joining this thread; the pipeline went on without it — hook-only meanwhile):
    // release only what this thread owns (its contexts, windows, hotkeys, the D3D objects no successor uses
    // while it lives), never what the running pipeline started (gamma whitelist thread, analysis overlay).
    auto abandoned = [&] { return g_renderLoopGen.load(std::memory_order_relaxed) != renderGen; };

    // Stop gamma whitelist polling thread
    if (!abandoned()) StopGammaWhitelistThread();

    // Unregister display power notifications
    UnregisterDisplayPowerNotification();

    // The analysis window is the GUI thread's for the session (created at startup; the analysis switch and hotkey show
    // and hide it): this destroys only one this thread made itself (DestroyAnalysisOverlay checks the owner).
    if (!abandoned()) DestroyAnalysisOverlay();

    // Cleanup monitor contexts. The cleanup loop releases D3D + destroys windows
    // without the lock (cross-thread readers only touch POD/atomic fields, which stay
    // valid); clear() itself is locked so a concurrent reader can't iterate a vector
    // whose elements are being destroyed.
    for (auto& ctx : g_monitors) {
        CleanupMonitorContext(&ctx);
    }
    {
        std::lock_guard<std::mutex> lk(g_monitorsMutex);
        g_monitors.clear();
    }
    g_mainHwnd = nullptr;

    // Pump any remaining messages
    while (PeekMessage(&msg, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessage(&msg);
    }

    ReleaseSharedD3DResources();

    CoUninitialize();

    // An abandoned thread that finally exits must not relabel a pipeline that kept running without it
    if (!abandoned()) SetStatus(L"Inactive");
    PostMessage(g_gui.hwndMain, WM_PROCESSING_EXITED, 0, 0);  // Signal GUI to update
}

// Every overlay render thread starts here: clears g_renderLoopStarted first (the new thread sets it once
// its init + MHC hygiene are done) and hands the thread its generation.
// A pending reinit request is moot for whatever starts now (a start is a whole initialization, and its MHC pass
// verifies the associations). Only the overlay render loop consumes these flags, so in hook mode, MHC-only or
// while suspended a request from a display wake, a settings change or an adapter change stayed latched for as
// long as the session ran, and the next overlay start ran a spurious forced reinit with an MHC remove + re-add on
// every display. What the MHC reapply request was for — the hardware LUT may be stale — is still owed: it
// becomes a transition burst (Calibration Loader kicks, no flicker).
static void SupersedePendingReinit() {
    g_forceReinit.store(false);
    // Without the window (no start comes before it) the request stays for whoever can serve it.
    if (g_gui.hwndMain && g_forceMhcReapply.exchange(false))
        PostMessage(g_gui.hwndMain, WM_MHC_RELOAD_HARDWARE, kMhcReloadPending, 0);
}

// The displays the overlay render thread launched last was built with (GUI thread): an analysis switch in overlay mode
// compares them with what the pipeline wants now (OverlayPipelineMonitors).
static std::vector<int> s_overlayMonitors;

static std::thread LaunchRenderThread(std::vector<MonitorLUTConfig> configs) {
    SupersedePendingReinit();   // every overlay start comes through here (StartProcessing, the hook's re-evaluation)
    g_renderLoopStarted.store(false);
    s_overlayMonitors.clear();
    for (const MonitorLUTConfig& c : configs) s_overlayMonitors.push_back(c.monitorIndex);
    return std::thread(ProcessingThreadFunc, std::move(configs), g_renderLoopGen.load());
}

// Check if any shader corrections are active.
// In DWM hook mode this determines whether the overlay thread is needed.
// Reads g_shaderCorrectionsActive (set by render thread) when overlay is running,
// falls back to GUI state check when overlay isn't running yet.
// Must mirror the conditions in render.cpp's shaderCorrActive evaluation to avoid
// silently dropping corrections when the overlay thread isn't started.
bool HasActiveShaderCorrections() {
    // Analysis overlay requires the render thread regardless of corrections
    if (g_analysisEnabled.load()) return true;
    // Render thread is the source of truth when running — use its last evaluation
    if (g_gui.processingThread.joinable())
        return g_shaderCorrectionsActive.load(std::memory_order_relaxed);
    // MHC/grayscale editor live preview needs the overlay
    if (MhcEditorNeedsOverlay()) return true;
    // Static GUI check when render thread is not running.
    // MHC suppression mirrors UpdateMhcFlagsLive() and the render loop's mhcG evaluation.
    bool desktopGamma = g_userDesktopGammaMode.load();
    std::lock_guard<std::mutex> lock(g_monitorSettingsMutex);
    for (const auto& ms : g_gui.monitorSettings) {
        bool sdrMhcP = ms.sdrMHC.enabled && ms.sdrMHC.primariesEnabled;
        bool sdrMhcG = ms.sdrMHC.enabled && MhcHasGrayscale(ms.sdrMHC, false);
        bool hdrMhcP = ms.hdrMHC.enabled && ms.hdrMHC.primariesEnabled;
        bool hdrMhcG = ms.hdrMHC.enabled && MhcHasGrayscale(ms.hdrMHC, true);

        // SDR: corrections not baked into MHC (DG is HDR-only, skip for SDR)
        const auto& sdr = ms.sdrColorCorrection;
        if (sdr.primariesEnabled && !sdrMhcP) return true;
        if (sdr.grayscale.enabled && !sdrMhcG) return true;
        if (sdr.grayscale.use24Gamma && !sdrMhcG) return true;
        if (sdr.fald.enabled && !g_dwmHookMode.load()) return true;   // runs under ACM (render gate checks the frame format)

        // HDR: tonemapping is the primary shader correction; DG only active if MHC not handling it
        const auto& hdr = ms.hdrColorCorrection;
        if (hdr.primariesEnabled && !hdrMhcP) return true;
        if (hdr.grayscale.enabled && !hdrMhcG) return true;
        if (hdr.tonemap.enabled && !g_dwmHookMode.load()) return true;
        if (hdr.fald.enabled && !g_dwmHookMode.load()) return true;
        if (desktopGamma && ms.hdrMHC.desktopGammaEnabled && !hdrMhcG) return true;
    }
    return false;
}

// Evaluate whether non-analysis shader corrections need the full overlay.
// Always iterates g_gui.monitorSettings — MUST only be called from the GUI thread.
bool EvalNonAnalysisShaderCorrections() {
    if (MhcEditorNeedsOverlay()) return true;
    bool desktopGamma = g_userDesktopGammaMode.load();
    std::lock_guard<std::mutex> lock(g_monitorSettingsMutex);
    for (const auto& ms : g_gui.monitorSettings) {
        bool sdrMhcP = ms.sdrMHC.enabled && ms.sdrMHC.primariesEnabled;
        bool sdrMhcG = ms.sdrMHC.enabled && MhcHasGrayscale(ms.sdrMHC, false);
        bool hdrMhcP = ms.hdrMHC.enabled && ms.hdrMHC.primariesEnabled;
        bool hdrMhcG = ms.hdrMHC.enabled && MhcHasGrayscale(ms.hdrMHC, true);

        const auto& sdr = ms.sdrColorCorrection;
        if (sdr.primariesEnabled && !sdrMhcP) return true;
        if (sdr.grayscale.enabled && !sdrMhcG) return true;
        if (sdr.grayscale.use24Gamma && !sdrMhcG) return true;
        if (sdr.fald.enabled && !g_dwmHookMode.load()) return true;

        const auto& hdr = ms.hdrColorCorrection;
        if (hdr.primariesEnabled && !hdrMhcP) return true;
        if (hdr.grayscale.enabled && !hdrMhcG) return true;
        if (hdr.tonemap.enabled && !g_dwmHookMode.load()) return true;
        if (hdr.fald.enabled && !g_dwmHookMode.load()) return true;
        // Desktop gamma is HDR-only. Check per-monitor desktopGammaEnabled (not global
        // g_desktopGammaMode) to avoid false positives on SDR monitors.
        if (desktopGamma && ms.hdrMHC.desktopGammaEnabled && !hdrMhcG) return true;
    }
    return false;
}

// Thread-safe wrapper: when the processing/analysis-only thread is running,
// returns a cached atomic to avoid iterating g_gui.monitorSettings from a non-GUI thread.
// GUI-thread callers update the atomic via EvalNonAnalysisShaderCorrections().
static bool HasNonAnalysisShaderCorrections() {
    if (g_gui.processingThread.joinable())
        return g_nonAnalysisCorrectionsActive.load(std::memory_order_relaxed);
    bool result = EvalNonAnalysisShaderCorrections();
    g_nonAnalysisCorrectionsActive.store(result, std::memory_order_relaxed);
    return result;
}

// Invalidate any detached (zombie) analysis-only thread and wait briefly for it
// to finish before a successor touches g_monitors / shared D3D state. A stale
// thread sees the generation bump, exits its loop, and skips shared-state
// teardown. Returns the new generation for the thread about to start.
// GUI thread only.
static unsigned RetireStaleAnalysisThread() {
    unsigned gen = g_analysisThreadGen.fetch_add(1) + 1;
    DWORD start = GetTickCount();
    while (g_analysisThreadAlive.load() > 0 && GetTickCount() - start < 1000)
        Sleep(10);
    if (g_analysisThreadAlive.load() > 0)
        std::cerr << "[Analysis-only] Stale analysis thread still alive after 1s wait; "
                     "proceeding (generation guard keeps it from touching shared state)" << std::endl;
    return gen;
}

// ============================================================================
// Lifecycle re-entrancy guard
// ============================================================================
// Stopping waits for the processing thread with a message pump (so the window stays
// responsive), and a pumped message can be another lifecycle request: a button, the tray, a
// calibration-pipe command (ReapplyProcessing = Stop + Start), WM_SHADER_STATE_CHANGED ->
// DwmHookReevaluateOverlay, WM_PROCESSING_EXITED. Nested, they joined the thread underneath
// the outer wait, which then waited on a closed handle and finally detach()ed a non-joinable
// std::thread — an uncaught std::system_error that aborts the process — or started a new
// thread the outer Stop then forgot about; a pumped WM_PROCESSING_EXITED could also re-arm the
// auto-restart timer and undo the user's Stop. DwmHookReevaluateOverlay pumps too (stopping the
// analysis-only thread) and starts threads, so it is a transition as well.
// While any transition runs, a nested Start/Stop only records the INTENT it expresses — the last
// one wins, and a Start after a Stop is a restart — and the intent is carried out once the outer
// transition has finished. (A Stop+Start pumped inside a Start, e.g. Apply, used to net to Stop;
// a Stop pumped inside a re-evaluation was not deferred at all and left a live, orphaned thread.)
enum class ProcTransition { Idle, Starting, Stopping, Reevaluating };
enum class ProcIntent { None, Start, Stop, Restart };
static ProcTransition g_procTransition = ProcTransition::Idle;   // GUI thread only
static ProcIntent g_pendingIntent = ProcIntent::None;            // GUI thread only

namespace {
struct TransitionScope {
    explicit TransitionScope(ProcTransition t) { g_procTransition = t; }
    ~TransitionScope() { g_procTransition = ProcTransition::Idle; }
    TransitionScope(const TransitionScope&) = delete;
    TransitionScope& operator=(const TransitionScope&) = delete;
};
}  // namespace

bool IsProcessingTransitionActive() { return g_procTransition != ProcTransition::Idle; }

// A Start/Stop asked for while a transition runs: remember what the caller wants to end up with.
static void RecordNestedIntent(bool start) {
    if (start) {
        g_pendingIntent = (g_pendingIntent == ProcIntent::Stop || g_pendingIntent == ProcIntent::Restart)
            ? ProcIntent::Restart : ProcIntent::Start;
    } else {
        g_pendingIntent = ProcIntent::Stop;
    }
    std::cout << "[Lifecycle] " << (start ? "Start" : "Stop")
              << " requested during a transition — carried out when it completes" << std::endl;
}

// Called by each transition when it has finished (g_procTransition is Idle again).
static void ReplayPendingIntent() {
    const ProcIntent intent = g_pendingIntent;
    g_pendingIntent = ProcIntent::None;
    switch (intent) {
    case ProcIntent::Start:   StartProcessing(); break;
    case ProcIntent::Stop:    StopProcessing(); break;
    case ProcIntent::Restart: StopProcessing(); StartProcessing(); break;
    case ProcIntent::None:    break;
    }
    if (g_procTransition == ProcTransition::Idle && g_deferredDestroyRequested.exchange(false) && g_gui.hwndMain) {
        PostMessage(g_gui.hwndMain, WM_DEFERRED_DESTROY, 0, 0);
    }
}

// Processing threads a Stop gave up joining (detached after its timeout) that may still be running.
// While one lives no new processing thread may start: if it ever unblocks it finishes its loop and runs
// its cleanup (g_monitors, the shared D3D device, hotkeys, the analysis overlay) against the state its
// successor owns. GUI thread only.
static std::vector<HANDLE> g_abandonedThreads;
static bool g_startDeferredByAbandoned = false;   // a StartProcessing was refused for that reason
static bool s_restartKeepsResidentHook = false;   // StartProcessingAfterOverlayLoss in progress

static void RememberAbandonedThread(HANDLE native) {
    g_renderLoopGen.fetch_add(1, std::memory_order_relaxed);   // an abandoned render loop exits if it unblocks
    HANDLE dup = nullptr;
    if (DuplicateHandle(GetCurrentProcess(), native, GetCurrentProcess(), &dup, SYNCHRONIZE, FALSE, 0))
        g_abandonedThreads.push_back(dup);
}

bool AbandonedProcessingThreadAlive() {
    for (size_t i = 0; i < g_abandonedThreads.size();) {
        if (WaitForSingleObject(g_abandonedThreads[i], 0) == WAIT_TIMEOUT) return true;
        CloseHandle(g_abandonedThreads[i]);
        g_abandonedThreads.erase(g_abandonedThreads.begin() + (ptrdiff_t)i);
    }
    return false;
}

bool TakeDeferredStartReady() {
    if (!g_startDeferredByAbandoned || AbandonedProcessingThreadAlive()) return false;
    g_startDeferredByAbandoned = false;
    return true;
}


// Wait for the CURRENT processing thread to exit, pumping GUI messages meanwhile. Re-checks
// before every wait that the thread is still the one it started waiting for (the pump is the
// only place it could have been joined or replaced), so it never waits on a closed handle and
// never joins/detaches someone else's thread. On timeout the thread is detached (last resort)
// and false is returned.
static bool JoinProcessingThreadPumping(DWORD timeoutMs) {
    if (!g_gui.processingThread.joinable()) return true;
    const std::thread::id waitingFor = g_gui.processingThread.get_id();
    auto stillOurs = [&] {
        return g_gui.processingThread.joinable() && g_gui.processingThread.get_id() == waitingFor;
    };
    bool sawQuit = false;
    WPARAM quitCode = 0;
    auto finish = [&](bool ok) {
        if (sawQuit) PostQuitMessage((int)quitCode);
        return ok;
    };
    const DWORD start = GetTickCount();
    for (;;) {
        if (!stillOurs()) return finish(true);   // joined (or detached) meanwhile by its own exit path
        const DWORD elapsed = GetTickCount() - start;
        if (elapsed >= timeoutMs) {
            RememberAbandonedThread((HANDLE)g_gui.processingThread.native_handle());
            g_gui.processingThread.detach();
            return finish(false);
        }
        const DWORD waitMs = (std::min)((DWORD)100, timeoutMs - elapsed);
        const DWORD r = WaitForSingleObject((HANDLE)g_gui.processingThread.native_handle(), waitMs);
        if (r == WAIT_OBJECT_0) {
            g_gui.processingThread.join();
            return finish(true);
        }
        if (r == WAIT_FAILED) Sleep(waitMs);   // never spin
        MSG msg;
        while (PeekMessage(&msg, nullptr, 0, 0, PM_REMOVE)) {
            if (msg.message == WM_QUIT) {
                sawQuit = true;
                quitCode = msg.wParam;
                break;
            }
            TranslateMessage(&msg);
            DispatchMessage(&msg);
        }
    }
}

// Start the lightweight analysis-only thread (DWM hook mode).
// Keeps hotkeys on g_gui.hwndMain (no overlay window to register them on).
static void StartAnalysisOnlyMode() {
    if (g_gui.processingThread.joinable()) {
        g_gui.processingThread.join();
    }
    if (AbandonedProcessingThreadAlive()) {   // see g_abandonedThreads
        std::cerr << "[DWM Hook] Analysis-only start skipped: a previous processing thread is still stuck" << std::endl;
        g_startDeferredByAbandoned = true;   // re-evaluated once it exits (TickRenderHealth)
        return;
    }
    unsigned gen = RetireStaleAnalysisThread();
    CreateAnalysisOverlay(GetModuleHandle(nullptr));
    g_analysisOnlyMode.store(true);
    g_running.store(true);
    g_gui.processingThread = std::thread(AnalysisOnlyThreadFunc, gen);
    std::cout << "[DWM Hook] Analysis-only mode started (no overlay)" << std::endl;
}

// Stop the analysis-only thread and wait for it to exit.
static void StopAnalysisOnlyMode() {
    g_running.store(false);
    if (!JoinProcessingThreadPumping(2000)) {
        // Detached: invalidate the zombie's generation so it exits even if
        // g_running is re-armed by a subsequent start before it notices
        g_analysisThreadGen.fetch_add(1);
    }
    g_analysisOnlyMode.store(false);
    std::cout << "[DWM Hook] Analysis-only mode stopped" << std::endl;
}

void AnalysisOnlyThreadFunc(unsigned generation) {
    // Lightweight processing thread: DD capture + analysis compute shader only.
    // No overlay windows, no swapchain, no pixel shader, no frame pacer.
    // `generation` guards against detached-zombie overlap: if it goes stale
    // (a stop timed out and detached us, or a successor thread started), exit
    // promptly and leave shared state to the current owner.
    g_analysisThreadAlive.fetch_add(1);
    struct AliveGuard { ~AliveGuard() { g_analysisThreadAlive.fetch_sub(1); } } aliveGuard;
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    // Enumerate monitors
    std::vector<HMONITOR> hMonitors;
    EnumDisplayMonitors(nullptr, nullptr, MonitorEnumProc, (LPARAM)&hMonitors);
    if (hMonitors.empty()) {
        std::cerr << "[Analysis-only] No monitors found" << std::endl;
        CoUninitialize();
        PostMessage(g_gui.hwndMain, WM_ANALYSIS_ONLY_EXITED, 0, 0);
        return;
    }

    // Init minimal D3D (device + context + analysis CS/CB only)
    if (!InitD3DAnalysisOnly()) {
        ReleaseSharedD3DResources();
        CoUninitialize();
        PostMessage(g_gui.hwndMain, WM_ANALYSIS_ONLY_EXITED, 0, 0);
        return;
    }

    // Set up primary monitor context (analysis only runs on primary)
    MonitorContext ctx = {};
    ctx.index = 0;
    ctx.monitor = hMonitors[0];
    ctx.enabled = true;

    MONITORINFO mi = { sizeof(mi) };
    GetMonitorInfo(ctx.monitor, &mi);
    ctx.x = mi.rcMonitor.left;
    ctx.y = mi.rcMonitor.top;
    ctx.width = mi.rcMonitor.right - mi.rcMonitor.left;
    ctx.height = mi.rcMonitor.bottom - mi.rcMonitor.top;

    // Init Desktop Duplication (captures desktop frames — no overlay needed).
    // On failure (e.g. started while the display is powered off) don't exit —
    // the WM_ANALYSIS_ONLY_EXITED handler would immediately restart us into
    // the same failure, churning start cycles. Fall through with
    // ctx.duplication null; the main loop's re-init guard retries with backoff
    // until the display returns.
    if (!InitDesktopDuplication(&ctx)) {
        std::cerr << "[Analysis-only] Desktop Duplication init failed, retrying in loop" << std::endl;
    }

    // Populate tonemap settings for TM indicator in analysis display
    {
        std::lock_guard<std::mutex> lock(g_monitorSettingsMutex);
        if (!g_gui.monitorSettings.empty()) {
            ctx.hdrColorCorrection = ConvertColorCorrection(
                g_gui.monitorSettings[0].hdrColorCorrection, true);
        }
    }

    {
        std::lock_guard<std::mutex> lk(g_monitorsMutex);
        g_monitors.push_back(std::move(ctx));
    }
    // Reference stays valid for the thread's lifetime: only this thread mutates
    // g_monitors while its generation is current, and successor threads retire
    // stale generations before touching the vector
    auto& mon = g_monitors[0];

    g_lastSuccessfulFrame = std::chrono::steady_clock::now();
    std::cout << "[Analysis-only] Running (" << mon.width << "x" << mon.height
              << (mon.isHDREnabled ? " HDR" : " SDR") << ")" << std::endl;

    int consecutiveErrors = 0;
    int ddReinitAttempts = 0;

    // Main analysis loop — blocking AcquireNextFrame for natural compositor-rate sync
    while (g_running.load() && g_analysisEnabled.load() &&
           g_analysisThreadGen.load() == generation) {
        // Check if we need to transition to full overlay (MHC editor or corrections)
        if (MhcEditorNeedsOverlay() || HasNonAnalysisShaderCorrections()) {
            std::cout << "[Analysis-only] Full overlay needed, transitioning" << std::endl;
            break;
        }

        // Desktop Duplication lost (display power-off, mode switch, driver
        // reset) or never came up: re-init with backoff instead of exiting —
        // init keeps failing while the display is off (possibly for hours), so
        // exiting would just make the GUI churn restart cycles. AcquireNextFrame
        // below is only ever reached with a live duplication (calling it through
        // a null one was the 0xc0000005 that killed the app when the primary
        // display powered off).
        if (!mon.duplication) {
            DWORD backoffMs = (ddReinitAttempts < 20) ? 100 : 1000;
            for (DWORD slept = 0; slept < backoffMs; slept += 100) {
                if (!g_running.load() || !g_analysisEnabled.load()) break;
                Sleep(100);
            }
            if (!g_running.load() || !g_analysisEnabled.load() ||
                g_analysisThreadGen.load() != generation)
                break;
            // A power cycle can hand the primary a new HMONITOR — re-resolve
            // instead of retrying a dead handle forever
            HMONITOR hPrimary = MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
            if (hPrimary && hPrimary != mon.monitor) {
                std::cout << "[Analysis-only] Primary HMONITOR changed, re-targeting" << std::endl;
                mon.monitor = hPrimary;
            }
            MONITORINFO nmi = { sizeof(nmi) };
            if (GetMonitorInfo(mon.monitor, &nmi)) {
                mon.x = nmi.rcMonitor.left;
                mon.y = nmi.rcMonitor.top;
                mon.width = nmi.rcMonitor.right - nmi.rcMonitor.left;
                mon.height = nmi.rcMonitor.bottom - nmi.rcMonitor.top;
            }
            if (!InitDesktopDuplication(&mon)) {
                ddReinitAttempts++;
                if (ddReinitAttempts == 20)
                    std::cout << "[Analysis-only] DD re-init still failing (display off?), backing off to 1s retries" << std::endl;
                continue;
            }
            ddReinitAttempts = 0;
            consecutiveErrors = 0;
            std::cout << "[Analysis-only] Desktop Duplication (re-)initialized" << std::endl;
        }

        DXGI_OUTDUPL_FRAME_INFO frameInfo;
        IDXGIResource* resource = nullptr;
        HRESULT hr = mon.duplication->AcquireNextFrame(100, &frameInfo, &resource);

        if (SUCCEEDED(hr)) {
            consecutiveErrors = 0;

            // Skip cursor-only updates (no desktop pixels changed): do not dispatch analysis
            // compute or corrupt frame-timing FPS with pointer moves.
            if (frameInfo.LastPresentTime.QuadPart == 0 && frameInfo.AccumulatedFrames == 0) {
                resource->Release();
                mon.duplication->ReleaseFrame();
                g_lastSuccessfulFrame = std::chrono::steady_clock::now();
                UpdateAnalysisDisplay(&mon);
                continue;
            }

            // Sync live tonemap settings for the TM indicator if any pending color correction arrived
            if (g_hasPendingColorCorrections.load(std::memory_order_acquire)) {
                std::vector<PendingColorCorrection> localUpdates;
                {
                    std::lock_guard<std::mutex> lock(g_colorCorrectionMutex);
                    localUpdates.swap(g_pendingColorCorrections);
                    g_hasPendingColorCorrections.store(false, std::memory_order_release);
                }
                for (const auto& update : localUpdates) {
                    if (update.monitorIndex == 0 && update.isHDR) {
                        mon.hdrColorCorrection = update.data;
                    }
                }
            }

            // Get texture from acquired frame
            ID3D11Texture2D* frameTexture = nullptr;
            HRESULT qiHr = resource->QueryInterface(__uuidof(ID3D11Texture2D), (void**)&frameTexture);
            resource->Release();
            if (FAILED(qiHr) || !frameTexture) {
                mon.duplication->ReleaseFrame();
                continue;
            }

            // Create or reuse SRV (same caching pattern as RenderMonitor)
            if (frameTexture != mon.lastCaptureTexture) {
                if (mon.captureSRV) {
                    mon.captureSRV->Release();
                    mon.captureSRV = nullptr;
                }
                D3D11_TEXTURE2D_DESC texDesc;
                frameTexture->GetDesc(&texDesc);

                // Detect capture format change (HDR toggle)
                if (mon.captureFormat != DXGI_FORMAT_UNKNOWN &&
                    texDesc.Format != mon.captureFormat) {
                    std::cout << "[Analysis-only] Capture format changed, re-init DD" << std::endl;
                    mon.analysisFrameCounter = 0;          // the held measurement is of the old format
                    mon.analysisReadbackPending = false;
                    frameTexture->Release();
                    mon.duplication->ReleaseFrame();
                    mon.duplication->Release();
                    mon.duplication = nullptr;
                    mon.lastCaptureTexture = nullptr;
                    continue;  // top-of-loop re-init guard retries with backoff
                }

                D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
                srvDesc.Format = texDesc.Format;
                srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
                srvDesc.Texture2D.MipLevels = 1;
                HRESULT srvHr = g_device->CreateShaderResourceView(frameTexture, &srvDesc, &mon.captureSRV);
                if (FAILED(srvHr)) {
                    frameTexture->Release();
                    mon.duplication->ReleaseFrame();
                    continue;
                }
                mon.lastCaptureTexture = frameTexture;
            }
            frameTexture->Release();

            // Dispatch analysis compute + readback (uses existing functions)
            DispatchAnalysisCompute(&mon);
            UpdateAnalysisDisplay(&mon);

            // Track frame timing (same ring buffer pattern as RenderMonitor)
            if (mon.lastFrameTime.time_since_epoch().count() > 0) {
                auto now = std::chrono::steady_clock::now();
                float frameMs = std::chrono::duration<float, std::milli>(now - mon.lastFrameTime).count();
                mon.frameTimeHistory[mon.frameTimeIndex] = frameMs;
                mon.frameTimeIndex = (mon.frameTimeIndex + 1) % 64;
                if (mon.frameTimeCount < 64) mon.frameTimeCount++;
            }
            mon.lastFrameTime = std::chrono::steady_clock::now();
            g_lastSuccessfulFrame = std::chrono::steady_clock::now();

            mon.duplication->ReleaseFrame();
        } else if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
            // Static screen: the readout still updates (the last frame was measured when it arrived)
            UpdateAnalysisDisplay(&mon);
            continue;
        } else if (hr == DXGI_ERROR_ACCESS_LOST) {
            std::cout << "[Analysis-only] ACCESS_LOST, re-initializing DD" << std::endl;
            if (mon.duplication) { mon.duplication->Release(); mon.duplication = nullptr; }
            if (mon.captureSRV) { mon.captureSRV->Release(); mon.captureSRV = nullptr; }
            mon.lastCaptureTexture = nullptr;
            // top-of-loop re-init guard retries with backoff
        } else {
            std::cerr << "[Analysis-only] AcquireNextFrame failed: 0x" << std::hex << hr << std::dec << std::endl;
            consecutiveErrors++;
            if (consecutiveErrors > 10) break;
            Sleep(100);
        }
    }

    // Determine exit reason for GUI handler
    bool needsFullOverlay = MhcEditorNeedsOverlay() || HasNonAnalysisShaderCorrections();

    // If our generation went stale we are a detached zombie: a successor thread
    // may already own g_monitors and the shared D3D globals, and the `mon`
    // reference may dangle. Touching any of it would corrupt the successor —
    // leak our objects instead (rare escape-hatch path) and exit quietly.
    if (g_analysisThreadGen.load() != generation) {
        std::cerr << "[Analysis-only] Stale thread exiting, skipping shared-state cleanup" << std::endl;
        CoUninitialize();
        return;
    }

    // Cleanup per-monitor resources
    if (mon.duplication) { mon.duplication->Release(); mon.duplication = nullptr; }
    if (mon.captureSRV) { mon.captureSRV->Release(); mon.captureSRV = nullptr; }
    mon.lastCaptureTexture = nullptr;
    if (mon.analysisUAV) { mon.analysisUAV->Release(); mon.analysisUAV = nullptr; }
    if (mon.analysisBuffer) { mon.analysisBuffer->Release(); mon.analysisBuffer = nullptr; }
    if (mon.analysisStagingBuffer) { mon.analysisStagingBuffer->Release(); mon.analysisStagingBuffer = nullptr; }
    {
        std::lock_guard<std::mutex> lk(g_monitorsMutex);
        g_monitors.clear();
    }

    ReleaseSharedD3DResources();
    CoUninitialize();

    // wParam: 1 = needs transition to full overlay, 0 = normal exit
    PostMessage(g_gui.hwndMain, WM_ANALYSIS_ONLY_EXITED, needsFullOverlay ? 1 : 0, 0);
}

// One mode's FALD layer is live-layer work in either engine. Hook mode also needs that mode's panel file:
// the hook runs nothing without one, and DesiredDwmHookStagingSet stages a display only for hook work
// (MonitorNeedsDwmHook). The overlay counts the switch alone (its render gate refuses a missing file and
// the overlay auto-sleeps), as before.
static bool FaldNeedsProcessing(const FaldSettings& fald) {
    return fald.enabled && (!g_dwmHookMode.load() || !fald.paramsPath.empty());
}

bool MonitorNeedsProcessing(const MonitorSettings& ms) {
    // A bypassed cube is no work: with nothing else to do, the live layers stop.
    bool hasLUT = !LiveLutPath(ms, false).empty() || !LiveLutPath(ms, true).empty();
    bool hasSdrColorCorrection = ms.sdrColorCorrection.primariesEnabled ||
                                 ms.sdrColorCorrection.grayscale.enabled ||
                                 ms.sdrColorCorrection.grayscale.use24Gamma ||
                                 FaldNeedsProcessing(ms.sdrColorCorrection.fald);
    bool hasHdrColorCorrection = ms.hdrColorCorrection.primariesEnabled ||
                                 ms.hdrColorCorrection.grayscale.enabled ||
                                 ms.hdrColorCorrection.tonemap.enabled ||
                                 FaldNeedsProcessing(ms.hdrColorCorrection.fald);
    bool hasDesktopGamma = g_userDesktopGammaMode.load();
    return hasLUT || hasSdrColorCorrection || hasHdrColorCorrection || hasDesktopGamma;
}

bool AnyMonitorNeedsProcessing() {
    std::lock_guard<std::mutex> lock(g_monitorSettingsMutex);
    for (const auto& ms : g_gui.monitorSettings)
        if (MonitorNeedsProcessing(ms)) return true;
    return false;
}

static bool AnyDesktopGammaConfiguredLocked();

// `settingsLockHeld`: the caller holds g_monitorSettingsMutex (it is not recursive; two of the three callers do).
static bool AnyDwmHookExtraModuleActive(bool settingsLockHeld) {
    // Suppress CP5 viewing/diagnostic modules while a DLC calibration session is active so neutral runs
    // don't keep the hook resident purely for warmth/deband/analysis.
    if (IsCalibrationSessionActive()) return false;
    const float db = g_dwmHookDebandStrength.load();
    const float wk = g_dwmHookWarmthKelvin.load();
    const int am = g_dwmHookAnalysisMode.load();
    // Deband only runs on FP16 displays (HDR or ACM SDR): never inject DwmHook.dll purely for deband on
    // a Legacy SDR-only desktop (otherwise the DLL sees zero active work and self-unloads).
    const bool debandNeeded = (std::isfinite(db) && db > 0.0f && AnyDxgiMonitorFp16());
    const bool warmthNeeded = (std::isfinite(wk) && wk > 0.0f && std::fabs(wk - 6500.0f) >= 1.0f);
    const bool analysisNeeded = (am >= 1 && am <= 3);
    // SDR Gamma 2.2 through the hook (H2/H3): the DLL must stay resident both while opted in (so
    // CreatePixelShader is armed for a fresh D3D11 device on Win+Ctrl+Shift+B, even when MHC Desktop Gamma
    // is currently active and will step aside automatically once spliced) AND while a splice is active on
    // the current dwm.exe (so SyncSdrGammaStateForDevice observes a same-PID device reset and clears the
    // kernel marker for live-revert). Standalone SDR Gamma skips DirectFlip/OverlayTestMode patches in dllmain.
    (void)settingsLockHeld;
    const bool sdrGammaNeeded =
        (g_dwmHookSdrGamma22.load() || IsDwmSdrGammaSplicedForCurrentDwm()) && AnyDxgiMonitorHdr();
    return debandNeeded || warmthNeeded || analysisNeeded || sdrGammaNeeded;
}

std::vector<DwmHookMonitorLUT> DesiredDwmHookStagingSet() {
    std::vector<DwmHookMonitorLUT> set;
    std::lock_guard<std::mutex> lock(g_monitorSettingsMutex);
    for (size_t i = 0; i < g_gui.monitorSettings.size() && i < g_gui.monitors.size(); i++) {
        const MonitorSettings& ms = g_gui.monitorSettings[i];
        // A monitor with only a FALD panel file, or only the HDR tonemapper, and no .cube still belongs
        // in the list: the hook runs that work on it (empty cube paths stage nothing). The panel file is
        // always staged when a path is set, enabled or not, so switching the layer on later rides the
        // shared config instead of a re-inject. A bypassed cube is staged too, for the same reason
        // (the hook skips it: DwmHookSharedConfig::lutOffMask). Whether the pipeline runs at all is
        // LiveLayersNeeded's call (a FALD layer needs it only switched on, in hook mode with its panel file).
        if (!MonitorNeedsDwmHook(ms.sdrPath, ms.hdrPath, ms.sdrColorCorrection, ms.hdrColorCorrection))
            continue;
        MONITORINFO mi = { sizeof(mi) };
        if (!GetMonitorInfo(g_gui.monitors[i], &mi)) continue;
        DwmHookMonitorLUT lut;
        lut.left = mi.rcMonitor.left;
        lut.top = mi.rcMonitor.top;
        lut.sdrLutPath = ms.sdrPath;
        lut.hdrLutPath = ms.hdrPath;
        lut.sdrFaldPath = ms.sdrColorCorrection.fald.paramsPath;
        lut.hdrFaldPath = ms.hdrColorCorrection.fald.paramsPath;
        set.push_back(lut);
    }
    // A display the hook applies the MHC calibration for (mhc_fallback.h) needs the hook resident. Its stage rides
    // the shared memory, so it is listed only when no display has hook work: a hook that is resident for another
    // display serves it as it is, without a re-injection.
    if (set.empty() && g_dwmHookMode.load()) {
        const bool extraModules = AnyDwmHookExtraModuleActive(/*settingsLockHeld=*/true);
        for (size_t i = 0; i < g_gui.monitorSettings.size() && i < g_gui.monitors.size(); i++) {
            if (!extraModules && !MhcFallbackWantsLiveLayers((int)i)) continue;
            MONITORINFO mi = { sizeof(mi) };
            if (!GetMonitorInfo(g_gui.monitors[i], &mi)) continue;
            DwmHookMonitorLUT lut;   // no files: the position alone
            lut.left = mi.rcMonitor.left;
            lut.top = mi.rcMonitor.top;
            set.push_back(lut);
        }
    }
    return set;
}

static bool AnyDesktopGammaConfiguredLocked() {
    for (const auto& ms : g_gui.monitorSettings)
        if (ms.hdrMHC.desktopGammaEnabled) return true;
    return false;
}

bool AnyDesktopGammaConfigured() {
    std::lock_guard<std::mutex> lock(g_monitorSettingsMutex);
    return AnyDesktopGammaConfiguredLocked();
}

std::vector<int> PipelineMonitorIndices(const std::vector<bool>& needsProcessing, bool desktopGammaConfigured,
                                        bool analysis) {
    std::vector<int> out;
    for (size_t i = 0; i < needsProcessing.size(); i++)
        if (needsProcessing[i] || desktopGammaConfigured || (analysis && i == 0)) out.push_back((int)i);
    return out;
}

static std::vector<int> WantedPipelineMonitorsLocked() {
    std::vector<bool> needs;
    needs.reserve(g_gui.monitorSettings.size());
    for (const auto& ms : g_gui.monitorSettings) needs.push_back(MonitorNeedsProcessing(ms));
    const int forceMon = g_previewForceMonitor.load(std::memory_order_acquire);
    if (forceMon >= 0 && forceMon < (int)needs.size()) needs[(size_t)forceMon] = true;
    // A display whose MHC calibration or CP5 in-DWM display module the DWM hook applies: the hook is its live layer.
    if (g_dwmHookMode.load()) {
        const bool extraModules = AnyDwmHookExtraModuleActive(/*settingsLockHeld=*/true);
        for (size_t i = 0; i < needs.size(); i++)
            if (extraModules || MhcFallbackWantsLiveLayers((int)i)) needs[i] = true;
    }
    return PipelineMonitorIndices(needs, AnyDesktopGammaConfiguredLocked(), g_analysisEnabled.load());
}

static std::vector<int> WantedPipelineMonitors() {
    std::lock_guard<std::mutex> lock(g_monitorSettingsMutex);
    return WantedPipelineMonitorsLocked();
}

bool LiveLayersNeeded() {
    return !WantedPipelineMonitors().empty();
}

bool OverlayPipelineMonitorsDiffer() {
    if (g_dwmHookMode.load() || !g_gui.isRunning || !g_gui.processingThread.joinable()) return false;
    return s_overlayMonitors != WantedPipelineMonitors();
}

std::vector<MonitorLUTConfig> BuildPipelineConfigs() {
    // Every display that needs processing; every display while desktop gamma is configured, even toggled off by
    // its hotkey (all join, as with the mode on, so turning it back on finds them); the analysis display (index 0,
    // where the overlay and the analysis-only thread measure) while analysis is on.
    std::vector<MonitorLUTConfig> configs;
    std::lock_guard<std::mutex> lock(g_monitorSettingsMutex);
    for (int i : WantedPipelineMonitorsLocked()) {
        const auto& ms = g_gui.monitorSettings[(size_t)i];
        MonitorLUTConfig config;
        config.monitorIndex = (int)i;
        config.sdrLutPath = LiveLutPath(ms, false);   // the overlay applies only what runs (a bypassed cube: none)
        config.hdrLutPath = LiveLutPath(ms, true);
        config.sdrColorCorrection = ConvertColorCorrection(ms.sdrColorCorrection, false);
        config.hdrColorCorrection = ConvertColorCorrection(ms.hdrColorCorrection, true);
        configs.push_back(config);
    }
    return configs;
}

static bool s_hookIdle = false;
bool DwmHookIdle() { return s_hookIdle; }
void SetDwmHookIdle(bool idle) { s_hookIdle = idle; }

void RestartLiveLayers() {
    StopProcessing();
    if (!g_userStopped.load() && !g_appShuttingDown.load()) StartProcessing();
}

bool AnyMonitorHasCorrections() {
    if (g_userDesktopGammaMode.load()) return true;   // desktop gamma is a global setting
    if (g_dwmHookMode.load() && AnyDwmHookExtraModuleActive(/*settingsLockHeld=*/false)) return true;
    std::lock_guard<std::mutex> lock(g_monitorSettingsMutex);
    for (const auto& ms : g_gui.monitorSettings) {
        if (MonitorNeedsProcessing(ms) || ms.sdrMHC.enabled || ms.hdrMHC.enabled ||
            ms.hdrColorCorrection.fald.enabled || ms.sdrColorCorrection.fald.enabled)
            return true;
    }
    return false;
}

static void StopProcessingImpl();

// The process's first start, timed for one startup log line (StartProcessing): the hook injection and an MHC start
// pass run on the GUI thread (an overlay thread runs its own pass later).
namespace {
struct FirstStartTiming {
    bool done = false;
    double injectMs = -1.0;     // < 0: no injection
    double mhcPassMs = -1.0;    // < 0: not on the GUI thread
};
FirstStartTiming s_firstStart;
double MsSince(std::chrono::steady_clock::time_point t) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
}
// RunMhcStartPass on the GUI thread (try-lock), timed on the first start.
void GuiThreadMhcStartPass() {
    const auto t = std::chrono::steady_clock::now();
    RunMhcStartPass({}, false);
    if (!s_firstStart.done) s_firstStart.mhcPassMs = MsSince(t);
}
}  // namespace

static void StartProcessingImpl() {
    if (g_gui.isRunning) return;
    // Bump watchdog epoch so any stale background re-injection from a prior session cannot interfere.
    InvalidateDwmWatchdogReinject(false);

    // Ensure any previous thread is joined before creating a new one
    // This handles the case where the thread exited (e.g., watchdog timeout)
    // but wasn't joined through StopProcessing()
    if (g_gui.processingThread.joinable()) {
        // A joinable thread with isRunning == false is normally one that has already exited (watchdog
        // or failure path) and only needs joining. But a STALE WM_PROCESSING_EXITED — posted by a
        // previous thread just before it died and dispatched after a quick stop/start — clears
        // isRunning while the NEW thread is alive; joining that one unbounded froze the GUI thread
        // (2026-09-12, DLC neutral entry/exit). Detect a live thread and stop it properly first.
        HANDLE h = (HANDLE)g_gui.processingThread.native_handle();
        if (WaitForSingleObject(h, 0) == WAIT_TIMEOUT) {
            FaldTrace("StartProcessing: leftover thread is ALIVE -> StopProcessing first");
            std::cerr << "StartProcessing: a processing thread is still alive while isRunning is false — stopping it first" << std::endl;
            g_gui.isRunning = true;          // let StopProcessing do its bounded stop/join
            StopProcessingImpl();            // inside this Start's transition: not the guarded entry
        } else {
            FaldTrace("StartProcessing: joining an exited leftover thread");
            g_gui.processingThread.join();
        }
    }
    // A thread a Stop gave up on is still alive (also covers the leftover just stopped above, if its
    // join timed out): a successor overlay thread would share the globals it still uses (g_monitors, the
    // shared D3D device). Overlay mode has nothing else to start: the whole start is deferred. Hook mode
    // injects as usual and only its overlay thread waits. The GUI's render-health tick picks either up
    // once that thread has exited (TakeDeferredStartReady).
    g_startDeferredByAbandoned = false;
    const bool overlayBlocked = AbandonedProcessingThreadAlive();
    if (overlayBlocked && !g_dwmHookMode.load()) {
        std::cerr << "StartProcessing: a previous processing thread is still stuck — start deferred until it exits"
                  << std::endl;
        g_startDeferredByAbandoned = true;
        SetStatus(L"Waiting for the stuck overlay thread to exit...");
        return;
    }

    SupersedePendingReinit();   // also for the starts that launch no overlay thread (hook-only, MHC-only)

    // Build config from all monitors with SDR LUT or color correction configured (or every monitor while desktop
    // gamma is configured: BuildPipelineConfigs). Empty exactly when !LiveLayersNeeded().
    std::vector<MonitorLUTConfig> configs = BuildPipelineConfigs();

    // The Windows tone map is not a live layer: it holds whether or not anything else runs, so an MHC-only setup
    // gets it too (C16). A start may follow a reset that dropped the DisplayConfig override: send it again.
    RequestWindowsToneMap(true);

    if (configs.empty()) {
        // Nothing for a processing thread or the hook. An MHC-only setup (the VRR-safe one) is not
        // an error: its profiles live at scanout. Give it the startup hygiene the processing thread
        // would have run (orphaned profile files, stale associations, re-assert the active ones) —
        // MHC-only configurations used to skip it entirely and read "configure at least one monitor".
        bool anyMhc = false;
        {
            std::lock_guard<std::mutex> lock(g_monitorSettingsMutex);
            for (const auto& ms : g_gui.monitorSettings) {
                if ((ms.sdrMHC.enabled && !ms.sdrMHC.profileName.empty()) ||
                    (ms.hdrMHC.enabled && !ms.hdrMHC.profileName.empty())) { anyMhc = true; break; }
            }
        }
        if (anyMhc) {
            // Startup hygiene once per process, a verify on every later start (no flicker). GUI thread: try-lock.
            GuiThreadMhcStartPass();
            SetStatus(L"Active (MHC profiles only - nothing else to run)");
        } else {
            SetStatus(L"Configure at least one monitor with LUT or color correction");
        }
        return;
    }

    // Save current settings as active (for comparison to detect changes)
    {
        std::lock_guard<std::mutex> lock(g_monitorSettingsMutex);
        g_gui.activeSettings = g_gui.monitorSettings;
    }

    FaldTrace("StartProcessing: before stale-hook check");
    if (!g_dwmHookMode.load() && IsDwmHookActive()) {
        FaldTrace("StartProcessing: stale hook -> uninject");
        // Overlay mode but a DwmHook.dll is still resident in dwm.exe (left by a previous session or
        // a mode switch that did not eject it): it would process the composed frame — overlay output
        // included — on top of the overlay's own layers. Eject it before starting the overlay.
        std::wcout << L"[DWM Hook] Stale hook resident in overlay mode — uninjecting" << std::endl;
        UninjectDwmHook();
    }

    if (g_dwmHookMode.load()) {
        // DWM Hook Mode: inject DLL into dwm.exe for LUT application
        std::wcout << L"[DWM Hook] Starting in DWM Hook mode" << std::endl;

        // Build monitor LUT list for injection (the configs above, filtered to displays with hook work)
        std::vector<DwmHookMonitorLUT> dwmMonitors = DesiredDwmHookStagingSet();
        // Nothing for the hook: none injected (act::HookStale watches for work) — unless one is still resident
        // (an overlay-loss restart keeps it): that one is the watchdog's and the reconcile's to judge.
        s_hookIdle = dwmMonitors.empty() && !IsDwmHookActive();

        std::wcout << L"[DWM Hook] " << dwmMonitors.size() << L" monitor(s) with hook work (cube / FALD / tonemap)"
                   << std::endl;

        std::wstring stagingWarning;   // LUT files the injection had to skip (unreadable)
        if (!dwmMonitors.empty() && s_restartKeepsResidentHook && DwmHookResidentWith(dwmMonitors)) {
            // The auto-restart after the overlay thread died: nothing ejected the hook since it was
            // injected with exactly this set — keep it, just bring its shared config up to date. Only
            // here: any other start (Apply, a pipe verb) may come with a re-exported file at the same
            // path or a rewritten routing file, which the DLL reads only at attach.
            std::wcout << L"[DWM Hook] Hook already resident with this staging set — not re-injecting" << std::endl;
            UpdateDwmHookSharedConfig();
        } else if (!dwmMonitors.empty()) {
            // SDR gamma 2.2 through the hook, switched live (dwm_inject.h PlanCp4LiveStep): the HDR MHC profiles'
            // desktop-gamma variants step aside BEFORE the DLL attaches, because a DLL that can evict live splices on
            // its first present — the flag it reads at its attach must already be the right one.
            Cp4LivePrepareForStart();
            const auto injectStart = std::chrono::steady_clock::now();
            std::wstring err = InjectDwmHook(dwmMonitors, &stagingWarning);
            if (!s_firstStart.done) s_firstStart.injectMs = MsSince(injectStart);
            // An injection that read every LUT file ends an earlier "could not be read" (the hook holds them now).
            if (err.empty() && stagingWarning.empty()) notify::Resolve(-1, L"hook", L"lut-read");
            if (err.empty() && !stagingWarning.empty()) {
                // Injected, but a LUT file could not be read: that display runs without its cube.
                // A warning, never a blocking dialog (a pipe-driven start must not block): the footer shows it in
                // amber, Events has the detail.
                SetStatus(L"Active (DWM Hook) - a LUT file could not be read");
                notify::Resolve(-1, L"hook", L"lut-read");   // this injection's list replaces the last one's
                notify::PostCondition(notify::Sev::Warning, -1, L"hook", L"lut-read", L"A 3D LUT file could not be read",
                                      stagingWarning + L"\n\nThat display runs without its 3D LUT.");
            }
            if (!err.empty()) {
                std::wcout << L"[DWM Hook] Injection failed" << std::endl;
                // Not running: activeSettings must not claim otherwise (it reads as "the user had it
                // running" to the auto-restart paths and to SettingsChanged).
                g_gui.activeSettings.clear();
                SetStatus(err.substr(0, err.find(L'\n')).c_str());
                // What follows (one retry, then the fall-back to the overlay: dwm_hook_stability.h) switches the
                // engine and starts the live layers again: not inside this start's transition. The GUI thread
                // takes it from the posted message once the transition is over (gui.cpp WM_DWMHOOK_START_FAILED),
                // and the user hears about it there: the notice and the Events entry carry this error.
                g_dwmHookStartError = err;
                // wParam 1: the pre-flight refused (dwmcore_scan.h), or the hook folder could not be secured
                // (dwm_hook_staging.h) — a retry would refuse again: fall back at once.
                const WPARAM noRetry = (DwmHookLivePreflightFailed() || DwmHookStagingRefused()) ? 1 : 0;
                if (g_gui.hwndMain) PostMessage(g_gui.hwndMain, WM_DWMHOOK_START_FAILED, noRetry, 0);
                return;
            }
        }

        // Note: ETW present-mode monitoring (dwm_etw_monitor) is strictly opt-in so normal 24/7
        // operation runs with zero kernel ETW overhead. StopProcessing tears it down if it was enabled.

        // Check if overlay is also needed (corrections or analysis configured)
        bool needOverlay = HasActiveShaderCorrections();
        bool needFullOverlay = HasNonAnalysisShaderCorrections();
        // HasNonAnalysisShaderCorrections already cached the result in g_nonAnalysisCorrectionsActive

        if (overlayBlocked && needOverlay) {
            // A stuck overlay thread is still alive: run hook-only for now; the render-health tick
            // re-evaluates the overlay once it has exited.
            std::cerr << "[DWM Hook] Overlay waits for a stuck processing thread to exit (hook runs meanwhile)"
                      << std::endl;
            g_startDeferredByAbandoned = true;
        }
        if (needOverlay && needFullOverlay && !overlayBlocked) {
            // Full overlay needed for shader corrections (not just analysis)
            // Clear LUT paths so shader only applies corrections
            std::cout << "[DWM Hook] Shader overlay ACTIVE (corrections-only passthrough, DWM hook handles LUT)" << std::endl;
            for (auto& cfg : configs) {
                cfg.sdrLutPath.clear();
                cfg.hdrLutPath.clear();
            }
            g_running = true;
            g_gui.isRunning = true;
            g_gui.restartRetryCount = 0;
            if (g_gui.hwndMain) KillTimer(g_gui.hwndMain, RESTART_TIMER_ID);
            RetireStaleAnalysisThread();  // full overlay owns g_monitors too
            g_gui.processingThread = LaunchRenderThread(configs);
        } else if (needOverlay && !needFullOverlay && !overlayBlocked) {
            // Only analysis active — use lightweight analysis-only mode (no overlay windows)
            std::cout << "[DWM Hook] Analysis-only mode (no overlay, DD capture + compute only)" << std::endl;
            g_gui.isRunning = true;
            g_gui.restartRetryCount = 0;
            if (g_gui.hwndMain) KillTimer(g_gui.hwndMain, RESTART_TIMER_ID);

            StartAnalysisOnlyMode();

            // No processing thread here either: the same MHC pass as the LUT-only start, before the whitelist
            // thread (its first desktop-gamma swap installs a variant the orphan scan must not race).
            GuiThreadMhcStartPass();

            // Start whitelist thread (analysis-only mode has g_monitors but
            // ProcessingThreadFunc isn't running to start it)
            StartGammaWhitelistThread();
        } else {
            // LUT-only mode: no overlay needed
            std::cout << "[DWM Hook] Shader overlay DISABLED (LUT-only mode, no overlay needed)" << std::endl;
            g_running = true;
            g_gui.isRunning = true;
            g_gui.restartRetryCount = 0;
            if (g_gui.hwndMain) KillTimer(g_gui.hwndMain, RESTART_TIMER_ID);

            // Create analysis overlay (for potential hotkey toggle)
            CreateAnalysisOverlay(GetModuleHandle(nullptr));

            // No processing thread to run the MHC pass: startup hygiene once per process, a verify after that
            // (it used to remove + re-add every profile on every hook start, and without the maintenance lock).
            // Before the whitelist thread, as the overlay thread does: its first desktop-gamma swap installs a
            // variant the orphan scan must not race.
            GuiThreadMhcStartPass();

            // Start whitelist thread (no ProcessingThreadFunc to start it)
            StartGammaWhitelistThread();
        }

        SetStatus(stagingWarning.empty() ? L"Active (DWM Hook)" : L"Active (DWM Hook) - a LUT file could not be read");

        // Start DWM hook watchdog timer (detects DWM restart / hook loss)
        g_dwmHookWatchdogRetries = 0;
        g_dwmHookStability.OnStart();
        if (g_gui.hwndMain)
            SetTimer(g_gui.hwndMain, DWM_HOOK_WATCHDOG_TIMER_ID, DWM_HOOK_WATCHDOG_INTERVAL_MS, nullptr);

        // The SDR gamma live switch: a stop's "off" ends here (also for the start that kept a resident hook).
        Cp4LiveNoteStarted();
        return;
    }

    g_running = true;
    g_gui.isRunning = true;
    g_gui.restartRetryCount = 0;  // Reset backoff on successful start
    if (g_gui.hwndMain) KillTimer(g_gui.hwndMain, RESTART_TIMER_ID);
    RetireStaleAnalysisThread();  // full overlay owns g_monitors too
    g_gui.processingThread = LaunchRenderThread(configs);

    SetStatus(L"Active");
}

void StartProcessing() {
    if (g_appShuttingDown.load()) {   // a teardown pump (or a replayed intent) must not start anything
        std::cout << "[Processing] Start ignored: shutting down" << std::endl;
        return;
    }
    if (g_procTransition != ProcTransition::Idle) { RecordNestedIntent(true); return; }
    const auto startStart = std::chrono::steady_clock::now();
    {
        TransitionScope scope(ProcTransition::Starting);
        StartProcessingImpl();
    }
    if (!s_firstStart.done) {
        s_firstStart.done = true;
        std::cout << "[Processing] first start " << (int)MsSince(startStart) << " ms (hook inject ";
        if (s_firstStart.injectMs >= 0.0) std::cout << (int)s_firstStart.injectMs << " ms"; else std::cout << "-";
        std::cout << ", MHC start pass ";
        if (s_firstStart.mhcPassMs >= 0.0) std::cout << (int)s_firstStart.mhcPassMs << " ms";
        else std::cout << "not on the GUI thread";
        std::cout << ")" << std::endl;
    }
    ReplayPendingIntent();
    RequestMhcFallback();   // the hook came up or did not: a display it stands in for (mhc_fallback.h)
}

void StartProcessingAfterOverlayLoss() {
    if (g_appShuttingDown.load()) return;
    // The overlay died (a failed GPU recovery among the causes: a TDR or driver reset can revert the MHC hardware LUT
    // while every association still reads right). The start only verifies associations; the reload is a burst — also
    // when this start waits for a transition in progress (it then replays as a plain start).
    if (g_gui.hwndMain) PostMessage(g_gui.hwndMain, WM_MHC_RELOAD_HARDWARE, kMhcReloadOverlayLoss, 0);
    if (g_procTransition != ProcTransition::Idle) { RecordNestedIntent(true); return; }
    {
        TransitionScope scope(ProcTransition::Starting);
        s_restartKeepsResidentHook = true;
        StartProcessingImpl();
        s_restartKeepsResidentHook = false;
    }
    ReplayPendingIntent();
    RequestMhcFallback();
}

void StopProcessing() {
    if (g_procTransition != ProcTransition::Idle) { RecordNestedIntent(false); return; }
    {
        TransitionScope scope(ProcTransition::Stopping);
        StopProcessingImpl();
    }
    ReplayPendingIntent();
    RequestMhcFallback();   // the hook is gone: a display it stood in for says so
}

static void StopProcessingImpl() {
    FaldTrace("StopProcessing: enter");
    // Cancel and join any in-flight background watchdog re-injection before tearing down live layers.
    InvalidateDwmWatchdogReinject(true);
    StopDwmEtwMonitor();
    FaldCoreGovLayersStopped();   // every FALD governor stops with the live layers: a rate-cap warning is over
    // Cancel any pending auto-restart (user explicitly wants stopped)
    g_gui.restartRetryCount = 0;
    if (g_gui.hwndMain) KillTimer(g_gui.hwndMain, RESTART_TIMER_ID);
    g_startDeferredByAbandoned = false;   // and a start deferred behind a stuck thread: stopped means stopped
    // The hook's live-delivery verdict polling and any pending / shown full-screen recompose end with the live layers
    // (both paths below: running or not, the hook is ejected). A recompose requested just before the stop used to
    // fire 150 ms after it — a topmost flash over a desktop nothing shades any more — and the verdict timer kept
    // polling deliveries the teardown had already dropped. A new injection asks for its own recompose.
    CancelHookVerdictPollsAndRecompose();

    // SDR gamma 2.2 switched live through the hook: before the DLL is ejected (both paths below) its spliced shaders
    // are evicted, so nothing of DesktopLUT's stays in dwm.exe's shader cache — the flag is withdrawn, DWM composes,
    // and the DLL's answer is waited for (400 ms at most; a miss leaves the splice marker set, which keeps the HDR MHC
    // variants' desktop gamma out: never both). Not when the session ends: its dwm.exe ends with it.
    if (g_sessionEnding.load()) Cp4LiveBeginStop();
    else DisengageCp4LiveSync(g_gui.hwndMain, 400);

    if (!g_gui.isRunning) {
        // Not running, but a thread that exited on its own may still be unjoined: join it now
        // (bounded) so it never reaches ~GUIState joinable, which calls std::terminate.
        JoinProcessingThreadPumping(2000);
        // ...and the hook may still be resident: the overlay thread died in hook mode (WM_PROCESSING_EXITED
        // clears isRunning but leaves the hook for the auto-restart) or a previous session left it. A Stop
        // means nothing stays on screen — e.g. corrections.disable_all used to leave the cube applied.
        // (Also a DLL that reverted itself because it could not render: no heartbeat, but still loaded.)
        if (DwmHookMayBeResident()) {
            std::cout << "[DWM Hook] Stop while not running: ejecting the resident hook" << std::endl;
            UninjectDwmHook(/*keepOwnSession=*/g_sessionEnding.load());
        }
        return;
    }

    SetStatus(L"Stopping...");
    g_running = false;

    // Stop whitelist thread (may have been started by ProcessingThreadFunc,
    // analysis-only mode, or LUT-only mode — idempotent if not running)
    StopGammaWhitelistThread();

    // Kill DWM hook watchdog timer
    if (g_gui.hwndMain)
        KillTimer(g_gui.hwndMain, DWM_HOOK_WATCHDOG_TIMER_ID);

    // (The hotkeys stay: they are the hub window's for the whole session.)

    // Stop analysis-only thread if running. g_running (cleared above) ends its loop; whether analysis is on stays the
    // user's (the analysis switch / hotkey, a Suspend): a restart (a cube change, an engine switch) brings it back,
    // and its window (the GUI thread's, for the session) stays as it is.
    if (g_analysisOnlyMode.load()) {
        // Thread will exit and post WM_ANALYSIS_ONLY_EXITED, but we handle cleanup here
        if (!JoinProcessingThreadPumping(2000)) {
            // Detached: invalidate the zombie's generation so it exits even if
            // g_running is re-armed by a subsequent start before it notices
            g_analysisThreadGen.fetch_add(1);
        }
        g_analysisOnlyMode.store(false);
    }

    // Uninject DWM hook if in DWM hook mode OR if the DLL is still resident. The GUI toggle stores
    // the new mode BEFORE calling StopProcessing, so switching hook mode OFF used to leave the DLL
    // injected: dwm.exe kept applying LUT/tonemap to the composed frame — including the overlay's
    // own output — while the overlay applied its layers too (double processing, 2026-09-12).
    // "Resident" includes a DLL that reverted itself (it could not render: no heartbeat, the watchdog's fall-back to
    // the overlay arrives here with hook mode already off): its module and the hook's shared memory go too.
    FaldTrace("StopProcessing: before hook check");
    if (g_dwmHookMode.load() || DwmHookMayBeResident()) {
        std::cout << "[DWM Hook] Stopping — uninjecting from dwm.exe" << std::endl;
        FaldTrace("StopProcessing: UninjectDwmHook begin");
        UninjectDwmHook(/*keepOwnSession=*/g_sessionEnding.load());
        FaldTrace("StopProcessing: UninjectDwmHook end");
    }

    // Signal wake event to unblock any CompClock/WaitForSingleObject in the render loop
    if (g_overlayWakeEvent) SetEvent(g_overlayWakeEvent);
    FaldTrace("StopProcessing: joining render thread");

    // Wait for the thread with a timeout (6 s: accounts for Sleep(500) in forced reinit + frame
    // sync), pumping GUI messages so the window stays responsive.
    if (!JoinProcessingThreadPumping(6000)) {
        // Timeout - detached (last resort, should not normally happen)
        std::cerr << "Processing thread shutdown timed out after 6000ms, detaching" << std::endl;
    }

    FaldTrace("StopProcessing: joined/detached");
    g_gui.isRunning = false;
    g_gui.activeSettings.clear();  // No longer running, clear active settings
    g_shaderCorrectionsActive.store(false);
    // Guarantee the status reflects the stop in every path. The "Inactive" sets
    // above only run inside the joinable-thread branch, which is skipped in the
    // DWM hook LUT-only and analysis-only modes (no host-side processing thread),
    // leaving the label stuck at "Stopping..." even though teardown completed.
    SetStatus(L"Inactive");
    UpdateTrayIcon(false);
    UpdateGUIState();
}

static void DwmHookReevaluateOverlayOnce();

void DwmHookReevaluateOverlay() {
    // Not re-entrant: StopAnalysisOnlyMode below pumps messages, and a nested re-evaluation could
    // start a thread underneath it. Fold it into one more pass instead.
    static bool againRequested = false;
    if (g_procTransition == ProcTransition::Reevaluating) { againRequested = true; return; }
    // Pumped from inside a Start/Stop: the transition owns the thread (a Stop has already
    // cleared g_running; starting an overlay here would leave a thread it then forgets).
    if (g_procTransition != ProcTransition::Idle) return;
    {
        // A transition itself: a Start/Stop pumped inside it (Stop button, pipe Stop+Start) is
        // recorded and carried out after this pass, never run underneath it.
        TransitionScope scope(ProcTransition::Reevaluating);
        do {
            againRequested = false;
            DwmHookReevaluateOverlayOnce();
        } while (againRequested && g_pendingIntent == ProcIntent::None);
    }
    ReplayPendingIntent();
}

void RestartHungOverlayThread() {
    // Hook mode: the hook is healthy and keeps applying the LUT / tonemap — only the overlay thread is
    // stuck. A full Stop would eject the hook before the join, and a join that times out would then
    // defer the re-inject behind the stuck thread: the LUT gone for good.
    if (g_appShuttingDown.load()) return;
    if (g_procTransition != ProcTransition::Idle || !g_gui.isRunning || !g_dwmHookMode.load()) return;
    if (!g_gui.processingThread.joinable() || g_analysisOnlyMode.load()) return;
    {
        TransitionScope scope(ProcTransition::Reevaluating);   // its WM_PROCESSING_EXITED is ours
        g_running = false;
        if (g_overlayWakeEvent) SetEvent(g_overlayWakeEvent);
        const bool joined = JoinProcessingThreadPumping(6000);
        if (g_appShuttingDown.load() || g_pendingIntent == ProcIntent::Stop) {
            // Shutdown or an explicit Stop arrived while pumping: do not re-arm g_running or relaunch.
        } else {
            g_running = true;   // hook mode: the hook is still running (an abandoned loop exits via its generation)
            if (joined) {
                DwmHookReevaluateOverlayOnce();   // a fresh overlay thread if one is still needed
            } else {
                std::cerr << "[Render health] the overlay thread did not exit; the hook keeps running and the "
                             "overlay restarts once that thread has exited" << std::endl;
                g_startDeferredByAbandoned = true;
            }
            SetStatus(L"Active (DWM Hook)");
        }
    }
    ReplayPendingIntent();
}

static void DwmHookReevaluateOverlayOnce() {
    if (!g_gui.isRunning || !g_dwmHookMode.load()) return;

    bool needAnalysis = g_analysisEnabled.load();
    // Evaluate directly from GUI thread and update cached atomic for analysis-only thread
    bool needFullOverlay = EvalNonAnalysisShaderCorrections();
    g_nonAnalysisCorrectionsActive.store(needFullOverlay, std::memory_order_relaxed);
    bool threadRunning = g_gui.processingThread.joinable();
    bool inAnalysisOnly = g_analysisOnlyMode.load();

    if (needFullOverlay) {
        // Full overlay needed (MHC preview, corrections, etc.)
        if (threadRunning && inAnalysisOnly) {
            // Transition: analysis-only → full overlay
            std::cout << "[DWM Hook] Transitioning analysis-only → full overlay" << std::endl;
            bool wasAnalysisOn = g_analysisEnabled.load();
            StopAnalysisOnlyMode();
            if (wasAnalysisOn) g_analysisEnabled.store(true);  // Restore — still wanted
        }
        if (!g_gui.processingThread.joinable() && AbandonedProcessingThreadAlive()) {
            // See g_abandonedThreads: no overlay thread while a previous one is still stuck.
            std::cerr << "[DWM Hook] Overlay start skipped: a previous processing thread is still stuck" << std::endl;
            g_startDeferredByAbandoned = true;   // re-evaluated once it exits (TickRenderHealth)
            return;
        }
        if (!g_gui.processingThread.joinable()) {
            std::cout << "[DWM Hook] Shader overlay now needed, starting DD" << std::endl;
            std::vector<MonitorLUTConfig> configs;
            {
                std::lock_guard<std::mutex> lock(g_monitorSettingsMutex);
                for (size_t i = 0; i < g_gui.monitorSettings.size(); i++) {
                    const auto& ms = g_gui.monitorSettings[i];
                    MonitorLUTConfig config;
                    config.monitorIndex = (int)i;
                    config.sdrColorCorrection = ConvertColorCorrection(ms.sdrColorCorrection, false);
                    config.hdrColorCorrection = ConvertColorCorrection(ms.hdrColorCorrection, true);
                    configs.push_back(config);
                }
            }
            g_running = true;
            RetireStaleAnalysisThread();  // full overlay owns g_monitors too
            g_gui.processingThread = LaunchRenderThread(configs);
        }
    } else if (needAnalysis) {
        // Analysis only (no other corrections need the overlay shader)
        if (threadRunning && !inAnalysisOnly) {
            // Full overlay running but only analysis needed — auto-sleep handles it.
            // When the overlay thread eventually exits via WM_PROCESSING_EXITED,
            // that handler will start analysis-only mode.
            return;
        }
        if (!threadRunning) {
            // Start analysis-only thread (no overlay windows, no swapchain)
            StartAnalysisOnlyMode();
        }
    } else {
        // Nothing needed
        if (threadRunning && inAnalysisOnly) {
            // Analysis was disabled, stop analysis-only thread
            StopAnalysisOnlyMode();
        }
        // Full overlay: auto-sleep handles it
    }
}

void UpdateColorCorrectionLive(int monitorIndex, bool isHDR, bool ictcpMode) {
    if (!g_gui.isRunning || monitorIndex < 0) {
        return;
    }

    // Snapshot and convert GUI settings under lock
    ColorCorrectionData cc;
    {
        std::lock_guard<std::mutex> settingsLock(g_monitorSettingsMutex);
        if (monitorIndex >= (int)g_gui.monitorSettings.size()) return;
        const auto& src = isHDR ? g_gui.monitorSettings[monitorIndex].hdrColorCorrection
                                : g_gui.monitorSettings[monitorIndex].sdrColorCorrection;
        cc = ConvertColorCorrection(src, isHDR);
    }

    // Queue the update for the processing thread
    std::lock_guard<std::mutex> lock(g_colorCorrectionMutex);
    // Remove any existing pending update for this monitor and mode
    g_pendingColorCorrections.erase(
        std::remove_if(g_pendingColorCorrections.begin(), g_pendingColorCorrections.end(),
            [monitorIndex, isHDR](const PendingColorCorrection& p) {
                return p.monitorIndex == monitorIndex && p.isHDR == isHDR;
            }),
        g_pendingColorCorrections.end());
    g_pendingColorCorrections.push_back({ monitorIndex, isHDR, cc, false, ictcpMode });
    g_hasPendingColorCorrections.store(true, std::memory_order_release);
    // Wake the render thread in case it is auto-sleeping — without this, corrections
    // queued while the overlay is dormant wait up to 500ms and then are still missed
    // because the auto-sleep path used to return unconditionally before the queue check.
    if (g_overlayWakeEvent) SetEvent(g_overlayWakeEvent);
}

bool SettingsChanged() {
    // Only check settings that require a full restart (LUT paths; and LUT bypass in overlay mode,
    // where bypassed cubes are not loaded — hook mode stages bypassed cubes and toggles them live).
    // Color corrections (primaries, grayscale, tonemapping, white point) are
    // live-updated via the pending queue and don't need a restart.
    // Compared per DISPLAY (settings slot), not per index or by count: a display arriving or
    // leaving is not by itself a change, but a newly attached display with a configured LUT is
    // (the running pipeline was built without it).
    const bool overlayMode = !g_dwmHookMode.load();
    auto effPath = [&](const MonitorSettings& s, bool hdr) -> const std::wstring& {
        return overlayMode ? LiveLutPath(s, hdr) : (hdr ? s.hdrPath : s.sdrPath);
    };
    std::lock_guard<std::mutex> lock(g_monitorSettingsMutex);
    for (size_t i = 0; i < g_gui.monitorSettings.size(); i++) {
        const MonitorSettings& ms = g_gui.monitorSettings[i];
        const MonitorSettings* active = nullptr;
        if (ms.slot >= 0) {
            for (const auto& a : g_gui.activeSettings) {
                if (a.slot == ms.slot) { active = &a; break; }
            }
        } else if (i < g_gui.activeSettings.size() && g_gui.activeSettings[i].slot < 0) {
            active = &g_gui.activeSettings[i];   // unidentified both times: same index
        }
        if (!active) {
            if (!effPath(ms, false).empty() || !effPath(ms, true).empty()) return true;
            continue;
        }
        if (effPath(ms, false) != effPath(*active, false) || effPath(ms, true) != effPath(*active, true)) {
            return true;
        }
    }

    return false;
}

