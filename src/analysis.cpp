// DesktopLUT - analysis.cpp
// Real-time frame analysis overlay

#include "analysis.h"
#include "globals.h"
#include "shader.h"
#include "render.h"
#include "gui.h"      // RequestDesktopRecompose
#include <iostream>
#include <iomanip>
#include <sstream>
#include <atomic>
#include <cmath>

// Fits the widest readout line (" Peak Y:  <7>  TM: ~<5>") in the 16 px Consolas font.
static constexpr int kAnalysisWindowWidth = 280;

// Window class name for analysis overlay
static const wchar_t* g_analysisClassName = L"DesktopLUT_Analysis";

// Cached font for analysis overlay (avoids CreateFont/DeleteObject per paint)
static HFONT g_analysisFont = nullptr;
static UINT g_analysisFontDpi = 0;

static UINT AnalysisDpi(HWND hwnd) {
    UINT dpi = hwnd ? GetDpiForWindow(hwnd) : 0;
    return dpi ? dpi : 96;
}

static int AnalysisScale(int px, UINT dpi) {
    return MulDiv(px, (int)dpi, 96);
}

static void EnsureAnalysisFont(HWND hwnd) {
    const UINT dpi = AnalysisDpi(hwnd);
    if (g_analysisFont && g_analysisFontDpi == dpi) return;
    if (g_analysisFont) {
        DeleteObject(g_analysisFont);
        g_analysisFont = nullptr;
        g_analysisFontDpi = 0;
    }
    g_analysisFont = CreateFont(AnalysisScale(16, dpi), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY, FIXED_PITCH | FF_MODERN, L"Consolas");
    g_analysisFontDpi = dpi;
}

static void PositionAnalysisOverlay(HWND hwnd, int height96, bool showWindow) {
    if (!hwnd) return;
    HMONITOR hMon = MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi = { sizeof(mi) };
    RECT work = { 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
    if (hMon && GetMonitorInfoW(hMon, &mi)) work = mi.rcWork;
    const UINT dpi = AnalysisDpi(hwnd);
    EnsureAnalysisFont(hwnd);
    const int width = AnalysisScale(kAnalysisWindowWidth, dpi);
    const int height = AnalysisScale(height96, dpi);
    const int margin = AnalysisScale(40, dpi);
    const int x = work.right - width - margin;
    const int y = work.top + margin;
    UINT flags = SWP_NOACTIVATE | (showWindow ? SWP_SHOWWINDOW : SWP_NOZORDER);
    SetWindowPos(hwnd, showWindow ? HWND_TOPMOST : nullptr, x, y, width, height, flags);
}

// Readback cadence. Time-driven and content-independent (T4.20): the old cadence counted desktop-change
// frames (dispatch on the 30th, read back 2 later), so a static screen — exactly what a test-pattern
// generator puts up — was never measured, and its rate depended on the refresh / content rate.
static const auto ANALYSIS_READBACK_INTERVAL = std::chrono::milliseconds(500);

// AnalysisDisplayData declared in analysis.h (shared with gui.cpp for hook polling)
// Definitions (non-static for cross-TU access):
AnalysisDisplayData g_pendingAnalysis = {};
std::atomic<bool> g_analysisDataReady{false};

// Analysis overlay window procedure
static LRESULT CALLBACK AnalysisWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_ERASEBKGND:
        return 1;  // Suppress — WM_PAINT does full double-buffered repaint
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);

        // Get client rect
        RECT rc;
        GetClientRect(hwnd, &rc);

        // Double buffering: create memory DC and bitmap
        HDC memDC = CreateCompatibleDC(hdc);
        HBITMAP memBitmap = CreateCompatibleBitmap(hdc, rc.right, rc.bottom);
        HBITMAP oldBitmap = (HBITMAP)SelectObject(memDC, memBitmap);

        // Fill background
        HBRUSH bgBrush = CreateSolidBrush(RGB(32, 32, 32));
        FillRect(memDC, &rc, bgBrush);
        DeleteObject(bgBrush);

        // Draw border
        HPEN borderPen = CreatePen(PS_SOLID, 1, RGB(80, 80, 80));
        HPEN oldPen = (HPEN)SelectObject(memDC, borderPen);
        HBRUSH oldBrush = (HBRUSH)SelectObject(memDC, GetStockObject(NULL_BRUSH));
        Rectangle(memDC, 0, 0, rc.right, rc.bottom);
        SelectObject(memDC, oldPen);
        SelectObject(memDC, oldBrush);
        DeleteObject(borderPen);

        // Get stored text from window property
        wchar_t* text = (wchar_t*)GetProp(hwnd, L"AnalysisText");
        if (text) {
            // Draw text
            const UINT dpi = AnalysisDpi(hwnd);
            EnsureAnalysisFont(hwnd);
            SetBkMode(memDC, TRANSPARENT);
            HFONT oldFont = (HFONT)SelectObject(memDC, g_analysisFont);

            // Parse and draw lines with different colors
            RECT textRc = rc;
            textRc.left += AnalysisScale(10, dpi);
            textRc.top += AnalysisScale(8, dpi);
            textRc.right -= AnalysisScale(10, dpi);

            // Split text by newlines and draw with appropriate colors
            std::wstring str(text);
            std::wistringstream stream(str);
            std::wstring line;
            int lineHeight = AnalysisScale(18, dpi);

            while (std::getline(stream, line)) {
                // Section headers in gray
                if (line.find(L"ANALYSIS") != std::wstring::npos ||
                    line.find(L"GAMUT") != std::wstring::npos ||
                    line.find(L"HISTOGRAM") != std::wstring::npos ||
                    line.find(L"CLIPPING") != std::wstring::npos ||
                    line.find(L"SESSION") != std::wstring::npos ||
                    line.find(L"FRAME TIMING") != std::wstring::npos ||
                    line.find(L"---") != std::wstring::npos) {
                    SetTextColor(memDC, RGB(180, 180, 180));
                    DrawText(memDC, line.c_str(), -1, &textRc, DT_LEFT | DT_SINGLELINE);
                } else if (line.find(L"TM: ~") != std::wstring::npos ||
                           line.find(L"TM: <") != std::wstring::npos) {
                    // Line with TM indicator - draw Peak part white, TM part colored
                    size_t tmPos = line.find(L"TM:");
                    if (tmPos != std::wstring::npos) {
                        // Draw first part (Peak) in white
                        std::wstring peakPart = line.substr(0, tmPos);
                        SetTextColor(memDC, RGB(255, 255, 255));
                        DrawText(memDC, peakPart.c_str(), -1, &textRc, DT_LEFT | DT_SINGLELINE);

                        // Calculate width of first part to offset TM part
                        SIZE textSize;
                        GetTextExtentPoint32(memDC, peakPart.c_str(), (int)peakPart.length(), &textSize);

                        // Draw TM part in appropriate color
                        std::wstring tmPart = line.substr(tmPos);
                        RECT tmRc = textRc;
                        tmRc.left += textSize.cx;
                        if (line.find(L"TM: ~") != std::wstring::npos) {
                            SetTextColor(memDC, RGB(255, 200, 100));  // Yellow - compressing
                        } else {
                            SetTextColor(memDC, RGB(100, 255, 100));  // Green - below threshold
                        }
                        DrawText(memDC, tmPart.c_str(), -1, &tmRc, DT_LEFT | DT_SINGLELINE);
                    }
                } else {
                    SetTextColor(memDC, RGB(255, 255, 255));
                    DrawText(memDC, line.c_str(), -1, &textRc, DT_LEFT | DT_SINGLELINE);
                }
                textRc.top += lineHeight;
            }

            SelectObject(memDC, oldFont);
        }

        // Blit to screen in one operation
        BitBlt(hdc, 0, 0, rc.right, rc.bottom, memDC, 0, 0, SRCCOPY);

        // Cleanup
        SelectObject(memDC, oldBitmap);
        DeleteObject(memBitmap);
        DeleteDC(memDC);

        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_UPDATE_ANALYSIS: {
        // Format text on UI thread (offloaded from render thread)
        if (!g_analysisDataReady.load()) return 0;

        AnalysisDisplayData data = g_pendingAnalysis;  // Copy
        g_analysisDataReady.store(false);

        std::wstringstream ss;

        if (data.isHDR) {
            ss << L" ANALYSIS (HDR)\n";
            ss << L"--------------------\n";
            ss << std::fixed << std::setprecision(1);
            float totalF = (float)data.result.totalPixels;
            // Format TM indicator based on tonemap state
            // Colors: Off=white, <threshold=green, ~compressing=yellow
            std::wstring tmStr;
            if (!data.tonemapEnabled) {
                tmStr = L"Off";
            } else {
                // Both static and dynamic: compare content peak vs target peak
                // Green (<target): content below target, tonemapper passing through
                // Yellow (~peak): content above target, tonemapper compressing
                std::wstringstream tmss;
                tmss << std::fixed << std::setprecision(0);
                if (data.result.peakNits > data.tonemapTargetPeak) {
                    // Content exceeds target - compressing to target (~ prefix, yellow)
                    tmss << L"~" << data.tonemapTargetPeak;
                } else {
                    // Content within target - passing through (< prefix, green)
                    tmss << L"<" << data.tonemapTargetPeak;
                }
                tmStr = tmss.str();
            }
            // Peak Y is what the tonemapper compares (luminance); Peak RGB is the CTA-861.3 basis (MaxCLL).
            ss << L" Peak Y:  " << std::setw(7) << data.result.peakNits << L"  TM: " << tmStr << L"\n";
            ss << L" Peak RGB: " << std::setw(7) << data.result.peakRgbNits << L"\n";
            // Show Min>0 (if all pixels were black, show 0)
            float minNonZero = (data.result.minNonZeroNits < 99999.0f) ? data.result.minNonZeroNits : 0.0f;
            ss << L" Avg:  " << std::setw(7) << data.result.avgNits << L"  Min>0:" << std::setprecision(3) << std::setw(6) << minNonZero << L"\n";
            ss << std::setprecision(1);
            // APL relative to target peak
            float apl = (data.targetPeak > 0.0f) ? (data.result.avgNits / data.targetPeak) * 100.0f : 0.0f;
            ss << L" APL:  " << std::setw(6) << apl << L"%  Min:  " << std::setprecision(3) << std::setw(6) << data.result.minNits << L"\n";
            ss << std::setprecision(1);
            ss << L"\n";
            ss << L" GAMUT\n";
            if (totalF > 0) {
                ss << L"   Rec.709:  " << std::setw(5) << (data.result.pixelsRec709 / totalF * 100.0f) << L"%\n";
                ss << L"   P3-D65:   " << std::setw(5) << (data.result.pixelsP3Only / totalF * 100.0f) << L"%\n";
                ss << L"   Rec.2020: " << std::setw(5) << (data.result.pixelsRec2020Only / totalF * 100.0f) << L"%\n";
                ss << L"   Out:      " << std::setw(5) << (data.result.pixelsOutOfGamut / totalF * 100.0f) << L"%\n";
            }
            ss << L"\n";
            ss << L" HISTOGRAM\n";
            if (totalF > 0) {
                ss << L"   0-203:    " << std::setw(5) << (data.result.histogram[0] / totalF * 100.0f) << L"%\n";
                ss << L"   203-1k:   " << std::setw(5) << (data.result.histogram[1] / totalF * 100.0f) << L"%\n";
                ss << L"   1k-2k:    " << std::setw(5) << (data.result.histogram[2] / totalF * 100.0f) << L"%\n";
                ss << L"   2k-4k:    " << std::setw(5) << (data.result.histogram[3] / totalF * 100.0f) << L"%\n";
                ss << L"   4000+:    " << std::setw(5) << (data.result.histogram[4] / totalF * 100.0f) << L"%\n";
            }
            ss << L"\n";
            ss << L" SESSION\n";
            ss << L"   MaxCLL:  " << std::setw(6) << (int)data.sessionMaxCLL << L" nits\n";
            ss << L"   MaxFALL: " << std::setw(6) << (int)data.sessionMaxFALL << L" nits\n";
            if (g_showFrameTiming.load()) {
                ss << L"\n";
                ss << L" FRAME TIMING\n";
                ss << std::setprecision(1);
                ss << L"   FPS:   " << std::setw(6) << data.frameTiming.fps << L"\n";
                ss << std::setprecision(2);
                ss << L"   Cur:   " << std::setw(6) << data.frameTiming.currentMs << L" ms\n";
                ss << L"   Avg:   " << std::setw(6) << data.frameTiming.avgMs << L" ms\n";
                ss << L"   Min:   " << std::setw(6) << data.frameTiming.minMs << L" ms\n";
                ss << L"   Max:   " << std::setw(6) << data.frameTiming.maxMs << L" ms\n";
                ss << L"   Jit:   " << std::setw(6) << data.frameTiming.jitterMs << L" ms\n";
                // Show pacer strategy and metrics
                {
                    const wchar_t* syncName = L"DwmFlush";
                    if (data.frameTiming.pacerStrategy == FramePacerStrategy::CompositorClockPredictive)
                        syncName = L"CC+Predict";
                    else if (data.frameTiming.pacerStrategy == FramePacerStrategy::DwmFlushPredictive)
                        syncName = L"Dwm+Predict";
                    else if (data.frameTiming.compositorClockAvailable)
                        syncName = L"CompClock";
                    ss << L"   Sync:  " << syncName << L"\n";
                }
                if (data.frameTiming.pacerStrategy != FramePacerStrategy::DwmFlushOnly) {
                    ss << L"   PJit:  " << std::setw(6) << data.frameTiming.syncJitterMs << L" ms\n";
                    ss << L"   Offs:  " << std::setw(6) << data.frameTiming.compositionOffsetMs << L" ms";
                    if (data.frameTiming.cadenceLocked) ss << L" [LOCK]";
                    ss << L"\n";
                    ss << L"   Spin:  " << std::setw(6) << data.frameTiming.spinWaitMs << L" ms\n";
                    ss << L"   Ovsh:  " << std::setw(6) << data.frameTiming.sleepOvershootMs << L" ms\n";
                    ss << L"   Drop:  " << std::setw(6) << data.frameTiming.droppedFrameCount << L"\n";
                    if (data.frameTiming.bufferJitterMs > 0.0f) {
                        ss << L"   BJit:  " << std::setw(6) << data.frameTiming.bufferJitterMs << L" ms\n";
                    }
                }
            }
        } else {
            ss << L" ANALYSIS (SDR)\n";
            ss << L"--------------------\n";
            ss << std::fixed << std::setprecision(0);
            // Convert to 8-bit values for SDR display
            int peak8 = (int)(data.result.peakNits / 80.0f * 255.0f);
            int min8 = (int)(data.result.minNits / 80.0f * 255.0f);
            int avg8 = (int)(data.result.avgNits / 80.0f * 255.0f);
            ss << L" Peak: " << std::setw(3) << peak8 << L" (" << std::setprecision(2) << (data.result.peakNits / 80.0f) << L")\n";
            ss << std::setprecision(0);
            ss << L" Min:  " << std::setw(3) << min8 << L" (" << std::setprecision(2) << (data.result.minNits / 80.0f) << L")\n";
            ss << std::setprecision(0);
            ss << L" Avg:  " << std::setw(3) << avg8 << L" (" << std::setprecision(2) << (data.result.avgNits / 80.0f) << L")\n";
            ss << L"\n";
            ss << L" CLIPPING\n";
            float totalF = (float)data.result.totalPixels;
            if (totalF > 0) {
                ss << std::setprecision(1);
                ss << L"   Black (<1):   " << std::setw(5) << (data.result.pixelsClipBlack / totalF * 100.0f) << L"%\n";
                ss << L"   White (>254): " << std::setw(5) << (data.result.pixelsClipWhite / totalF * 100.0f) << L"%\n";
            }
            ss << L"\n";
            ss << L" GAMUT\n";
            if (totalF > 0) {
                ss << L"   sRGB:  " << std::setw(5) << (data.result.pixelsRec709 / totalF * 100.0f) << L"%\n";
                ss << L"   Wide:  " << std::setw(5) << ((data.result.pixelsP3Only + data.result.pixelsRec2020Only + data.result.pixelsOutOfGamut) / totalF * 100.0f) << L"%\n";
            }
            if (g_showFrameTiming.load()) {
                ss << L"\n";
                ss << L" FRAME TIMING\n";
                ss << std::setprecision(1);
                ss << L"   FPS:   " << std::setw(6) << data.frameTiming.fps << L"\n";
                ss << std::setprecision(2);
                ss << L"   Cur:   " << std::setw(6) << data.frameTiming.currentMs << L" ms\n";
                ss << L"   Avg:   " << std::setw(6) << data.frameTiming.avgMs << L" ms\n";
                ss << L"   Min:   " << std::setw(6) << data.frameTiming.minMs << L" ms\n";
                ss << L"   Max:   " << std::setw(6) << data.frameTiming.maxMs << L" ms\n";
                ss << L"   Jit:   " << std::setw(6) << data.frameTiming.jitterMs << L" ms\n";
                // Show pacer strategy and metrics
                {
                    const wchar_t* syncName = L"DwmFlush";
                    if (data.frameTiming.pacerStrategy == FramePacerStrategy::CompositorClockPredictive)
                        syncName = L"CC+Predict";
                    else if (data.frameTiming.pacerStrategy == FramePacerStrategy::DwmFlushPredictive)
                        syncName = L"Dwm+Predict";
                    else if (data.frameTiming.compositorClockAvailable)
                        syncName = L"CompClock";
                    ss << L"   Sync:  " << syncName << L"\n";
                }
                if (data.frameTiming.pacerStrategy != FramePacerStrategy::DwmFlushOnly) {
                    ss << L"   PJit:  " << std::setw(6) << data.frameTiming.syncJitterMs << L" ms\n";
                    ss << L"   Offs:  " << std::setw(6) << data.frameTiming.compositionOffsetMs << L" ms";
                    if (data.frameTiming.cadenceLocked) ss << L" [LOCK]";
                    ss << L"\n";
                    ss << L"   Spin:  " << std::setw(6) << data.frameTiming.spinWaitMs << L" ms\n";
                    ss << L"   Ovsh:  " << std::setw(6) << data.frameTiming.sleepOvershootMs << L" ms\n";
                    ss << L"   Drop:  " << std::setw(6) << data.frameTiming.droppedFrameCount << L"\n";
                    if (data.frameTiming.bufferJitterMs > 0.0f) {
                        ss << L"   BJit:  " << std::setw(6) << data.frameTiming.bufferJitterMs << L" ms\n";
                    }
                }
            }
        }

        // Update window
        std::wstring text = ss.str();
        wchar_t* textCopy = (wchar_t*)malloc((text.length() + 1) * sizeof(wchar_t));
        if (textCopy) {
            wcscpy_s(textCopy, text.length() + 1, text.c_str());

            wchar_t* oldText = (wchar_t*)GetProp(hwnd, L"AnalysisText");
            if (oldText) free(oldText);
            SetProp(hwnd, L"AnalysisText", textCopy);

            // Window heights depend on frame timing visibility and pacer metrics
            // HDR: 450 base, +160 with frame timing, +108 with pacer metrics (6 lines: PJit/Offs/Spin/Ovsh/Drop + BJit)
            // SDR: 260 base, +160 with frame timing, +108 with pacer metrics
            bool showTiming = g_showFrameTiming.load();
            bool showPacer = showTiming && data.frameTiming.pacerStrategy != FramePacerStrategy::DwmFlushOnly;
            int height = data.isHDR ? 450 : 260;
            if (showTiming) height += 160;
            if (showPacer) height += 108;

            // Only resize when height or DPI-scaled width actually changes (avoids triggering unnecessary repaints)
            const UINT dpi = AnalysisDpi(hwnd);
            EnsureAnalysisFont(hwnd);
            const int scaledW = AnalysisScale(kAnalysisWindowWidth, dpi);
            const int scaledH = AnalysisScale(height, dpi);
            RECT curRc;
            GetWindowRect(hwnd, &curRc);
            if ((curRc.right - curRc.left) != scaledW || (curRc.bottom - curRc.top) != scaledH)
                PositionAnalysisOverlay(hwnd, height, false);
            InvalidateRect(hwnd, nullptr, FALSE);
        }
        return 0;
    }
    case WM_DESTROY:
        // Free stored text
        {
            wchar_t* text = (wchar_t*)RemoveProp(hwnd, L"AnalysisText");
            if (text) free(text);
        }
        return 0;
    }
    return DefWindowProc(hwnd, msg, wParam, lParam);
}

bool CreateAnalysisOverlay(HINSTANCE hInstance) {
    // Skip if already created (hook-only mode creates it early, overlay thread must not duplicate).
    // Validate with IsWindow: if the thread that owned the window has since exited, USER
    // destroyed the window and g_analysisHwnd is now a stale handle — recreate it rather than
    // return success on a dead handle (which would leave the analysis display permanently blank).
    HWND existing = g_analysisHwnd.load(std::memory_order_acquire);
    if (existing && IsWindow(existing)) return true;
    g_analysisHwnd.store(nullptr, std::memory_order_release);

    // Register window class
    WNDCLASSEX wc = { sizeof(WNDCLASSEX) };
    wc.lpfnWndProc = AnalysisWndProc;
    wc.hInstance = hInstance;
    wc.lpszClassName = g_analysisClassName;
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    RegisterClassEx(&wc);

    // Create window (initially hidden)
    // Position: top-right with 40px margin
    int width = kAnalysisWindowWidth;
    int height = 450;  // Tall enough for all HDR stats
    int margin = 40;
    int screenW = GetSystemMetrics(SM_CXSCREEN);
    int x = screenW - width - margin;
    int y = margin;

    // Create cached font (reused by WM_PAINT handler)
    if (!g_analysisFont) {
        g_analysisFont = CreateFont(16, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
            CLEARTYPE_QUALITY, FIXED_PITCH | FF_MODERN, L"Consolas");
    }

    HWND hwnd = CreateWindowEx(
        WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
        g_analysisClassName, L"",
        WS_POPUP,
        x, y, width, height,
        nullptr, nullptr, hInstance, nullptr);

    if (!hwnd) {
        std::cerr << "Failed to create analysis overlay window" << std::endl;
        return false;
    }

    // Set window opacity (90% opaque)
    SetLayeredWindowAttributes(hwnd, 0, 230, LWA_ALPHA);

    // Exclude from capture
    SetWindowDisplayAffinity(hwnd, WDA_EXCLUDEFROMCAPTURE);

    g_analysisHwnd.store(hwnd, std::memory_order_release);
    std::cout << "Analysis overlay created" << std::endl;
    return true;
}

void DestroyAnalysisOverlay() {
    // Only the thread that owns the window destroys it. The GUI thread creates it at startup and owns it for the session
    // (the analysis switch and hotkey show and hide it there); a render thread's teardown calling this used to clear the
    // handle and delete the font under a window DestroyWindow refuses to destroy from another thread.
    HWND hwnd = g_analysisHwnd.load(std::memory_order_acquire);
    if (hwnd && IsWindow(hwnd) &&
        GetWindowThreadProcessId(hwnd, nullptr) != GetCurrentThreadId())
        return;
    if (hwnd) {
        g_analysisHwnd.store(nullptr, std::memory_order_release);
        DestroyWindow(hwnd);
    }
    if (g_analysisFont) {
        DeleteObject(g_analysisFont);
        g_analysisFont = nullptr;
        g_analysisFontDpi = 0;
    }
}

void ShowAnalysisOverlay() {
    HWND hwnd = g_analysisHwnd.load(std::memory_order_acquire);
    if (hwnd) {
        // Reset session tracking and pacer stats when overlay is opened.
        // Benign race: render thread may overwrite with a new max, but worst case
        // is session tracking restarts cleanly next cycle (cosmetic display data only).
        {
            std::lock_guard<std::mutex> lk(g_monitorsMutex);
            for (auto& ctx : g_monitors) {
                ctx.sessionMaxCLL = 0.0f;
                ctx.sessionMaxFALL = 0.0f;
            }
        }
        g_resetPacerStats.store(true);
        // The measurement still held is from before the readout was off (the screen may have changed since,
        // even its HDR mode): drop it, and recompose the desktop so a static screen yields a fresh frame.
        g_analysisMeasureReset.store(true);
        RequestDesktopRecompose();

        // Set initial placeholder text
        const wchar_t* initialText = L" ANALYSIS\n--------------------\n Collecting data...";
        wchar_t* textCopy = (wchar_t*)malloc((wcslen(initialText) + 1) * sizeof(wchar_t));
        if (textCopy) {
            wcscpy_s(textCopy, wcslen(initialText) + 1, initialText);
            wchar_t* oldText = (wchar_t*)GetProp(hwnd, L"AnalysisText");
            if (oldText) free(oldText);
            SetProp(hwnd, L"AnalysisText", textCopy);
        }

        // Reposition for current primary monitor work area & DPI, show window, and force to top of z-order
        PositionAnalysisOverlay(hwnd, 450, true);

        // Force immediate repaint
        InvalidateRect(hwnd, nullptr, TRUE);
        UpdateWindow(hwnd);

        g_analysisEnabled.store(true);
        std::cout << "Analysis overlay shown" << std::endl;
    }
}

void HideAnalysisOverlay() {
    // Off whether or not a window is there (a switch-off must never leave the flag on, which keeps the engine running).
    g_analysisEnabled.store(false);
    HWND hwnd = g_analysisHwnd.load(std::memory_order_acquire);
    if (hwnd) {
        ShowWindow(hwnd, SW_HIDE);
        std::cout << "Analysis overlay hidden" << std::endl;
    }
}

void ToggleAnalysisOverlay() {
    if (g_analysisEnabled.load()) {
        HideAnalysisOverlay();
    } else {
        ShowAnalysisOverlay();
    }
}

bool IsAnalysisOverlayVisible() {
    return g_analysisEnabled.load();
}

bool CreateAnalysisResources(MonitorContext* ctx) {
    if (!g_analysisCS || !g_analysisCB) {
        return false;  // Compute shader not available
    }

    // Create structured buffer for analysis results (layout: shader.h analysis_slot)
    D3D11_BUFFER_DESC bufDesc = {};
    bufDesc.ByteWidth = kAnalysisOutputUints * sizeof(uint32_t);
    bufDesc.Usage = D3D11_USAGE_DEFAULT;
    bufDesc.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    bufDesc.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    bufDesc.StructureByteStride = sizeof(uint32_t);  // Each element is a uint

    HRESULT hr = g_device->CreateBuffer(&bufDesc, nullptr, &ctx->analysisBuffer);
    if (FAILED(hr)) {
        std::cerr << "Monitor " << ctx->index << " failed to create analysis buffer: 0x"
                  << std::hex << hr << std::dec << std::endl;
        return false;
    }

    // UAV over every output uint
    D3D11_UNORDERED_ACCESS_VIEW_DESC uavDesc = {};
    uavDesc.Format = DXGI_FORMAT_UNKNOWN;
    uavDesc.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    uavDesc.Buffer.FirstElement = 0;
    uavDesc.Buffer.NumElements = kAnalysisOutputUints;

    hr = g_device->CreateUnorderedAccessView(ctx->analysisBuffer, &uavDesc, &ctx->analysisUAV);
    if (FAILED(hr)) {
        std::cerr << "Monitor " << ctx->index << " failed to create analysis UAV: 0x"
                  << std::hex << hr << std::dec << std::endl;
        ctx->analysisBuffer->Release();
        ctx->analysisBuffer = nullptr;
        return false;
    }

    // Staging buffer for the async readback (UpdateAnalysisDisplay: copy queued, mapped DO_NOT_WAIT later)
    D3D11_BUFFER_DESC stagingDesc = {};
    stagingDesc.ByteWidth = kAnalysisOutputUints * sizeof(uint32_t);
    stagingDesc.Usage = D3D11_USAGE_STAGING;
    stagingDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;

    hr = g_device->CreateBuffer(&stagingDesc, nullptr, &ctx->analysisStagingBuffer);
    if (FAILED(hr)) {
        std::cerr << "Monitor " << ctx->index << " failed to create analysis staging buffer" << std::endl;
        if (ctx->analysisUAV) { ctx->analysisUAV->Release(); ctx->analysisUAV = nullptr; }
        if (ctx->analysisBuffer) { ctx->analysisBuffer->Release(); ctx->analysisBuffer = nullptr; }
        ctx->analysisStagingBuffer = nullptr;
        return false;
    }

    // Fresh resources: no result yet, nothing queued; the first readback goes as soon as a frame is measured.
    ctx->analysisFrameCounter = 0;
    ctx->analysisReadbackPending = false;
    ctx->analysisLastReadbackQueued = {};
    std::cout << "Monitor " << ctx->index << " analysis resources created" << std::endl;
    return true;
}


// Runs on EVERY acquired desktop frame, while the frame is held (the duplication texture is not a valid
// source once released). One 256-thread group over 3600 samples — negligible next to the overlay's own
// passes — so the result buffer always holds the statistics of the latest desktop frame, including the
// last one before the screen went static. Callers skip re-processed / settle frames (released texture).
// The readout was (re)enabled: forget the measurement held from before (analysis thread only).
static void ConsumeAnalysisMeasureReset(MonitorContext* ctx) {
    if (!g_analysisMeasureReset.exchange(false)) return;
    ctx->analysisFrameCounter = 0;
    ctx->analysisReadbackPending = false;
    ctx->analysisLastReadbackQueued = {};
}

void DispatchAnalysisCompute(MonitorContext* ctx) {
    ConsumeAnalysisMeasureReset(ctx);
    if (!g_analysisCS || !g_analysisCB || !ctx->captureSRV) return;

    // Create resources on first use
    if (!ctx->analysisBuffer) {
        if (!CreateAnalysisResources(ctx)) {
            return;
        }
    }

    // Update constant buffer with frame dimensions and HDR state
    D3D11_MAPPED_SUBRESOURCE mapped;
    if (SUCCEEDED(g_context->Map(g_analysisCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
        uint32_t* udata = (uint32_t*)mapped.pData;
        udata[0] = (uint32_t)ctx->width;
        udata[1] = (uint32_t)ctx->height;
        udata[2] = ctx->isHDREnabled ? 1 : 0;
        udata[3] = ctx->isFP16SDR ? 1 : 0;
        g_context->Unmap(g_analysisCB, 0);
    }

    // Clear the analysis buffer (unused tail slots stay 0)
    UINT clearVal[4] = { 0, 0, 0, 0 };
    g_context->ClearUnorderedAccessViewUint(ctx->analysisUAV, clearVal);

    // Dispatch compute shader
    g_context->CSSetShader(g_analysisCS, nullptr, 0);
    g_context->CSSetConstantBuffers(0, 1, &g_analysisCB);
    g_context->CSSetShaderResources(0, 1, &ctx->captureSRV);
    g_context->CSSetUnorderedAccessViews(0, 1, &ctx->analysisUAV, nullptr);
    g_context->Dispatch(1, 1, 1);

    // Unbind resources
    ID3D11UnorderedAccessView* nullUAV = nullptr;
    g_context->CSSetUnorderedAccessViews(0, 1, &nullUAV, nullptr);
    ID3D11ShaderResourceView* nullSRV = nullptr;
    g_context->CSSetShaderResources(0, 1, &nullSRV);

    ctx->analysisFrameCounter++;   // a result now exists
}

static void ComputeFrameTimingStats(MonitorContext* ctx) {
    if (ctx->frameTimeCount == 0) return;

    float sum = 0.0f;
    float minMs = 1000.0f;
    float maxMs = 0.0f;

    for (int i = 0; i < ctx->frameTimeCount; i++) {
        float t = ctx->frameTimeHistory[i];
        sum += t;
        if (t < minMs) minMs = t;
        if (t > maxMs) maxMs = t;
    }

    float avgMs = sum / ctx->frameTimeCount;

    // Compute variance
    float varSum = 0.0f;
    for (int i = 0; i < ctx->frameTimeCount; i++) {
        float diff = ctx->frameTimeHistory[i] - avgMs;
        varSum += diff * diff;
    }
    float variance = varSum / ctx->frameTimeCount;

    // Current frame time is the most recent
    int lastIdx = (ctx->frameTimeIndex + 63) % 64;
    float currentMs = ctx->frameTimeHistory[lastIdx];

    ctx->frameTimingStats.currentMs = currentMs;
    ctx->frameTimingStats.minMs = minMs;
    ctx->frameTimingStats.maxMs = maxMs;
    ctx->frameTimingStats.avgMs = avgMs;
    ctx->frameTimingStats.jitterMs = sqrtf(variance);  // Std dev
    ctx->frameTimingStats.fps = (avgMs > 0.0f) ? (1000.0f / avgMs) : 0.0f;
}

// Call on EVERY loop iteration — a new frame or not (WAIT_TIMEOUT, cursor-only frames): every
// ANALYSIS_READBACK_INTERVAL it queues a copy of the latest result to staging, and it maps that copy
// with DO_NOT_WAIT on a later call once the GPU has finished it. Never stalls the render loop.
void UpdateAnalysisDisplay(MonitorContext* ctx) {
    ConsumeAnalysisMeasureReset(ctx);
    HWND analysisHwnd = g_analysisHwnd.load(std::memory_order_acquire);
    if (!analysisHwnd) return;  // Caller already gates on g_analysisEnabled
    if (!ctx->analysisBuffer || !ctx->analysisStagingBuffer) return;
    if (ctx->analysisFrameCounter == 0) return;   // nothing measured yet

    ID3D11Buffer* staging = ctx->analysisStagingBuffer;
    if (!ctx->analysisReadbackPending) {
        const auto now = std::chrono::steady_clock::now();
        if (ctx->analysisLastReadbackQueued != std::chrono::steady_clock::time_point{} &&
            now - ctx->analysisLastReadbackQueued < ANALYSIS_READBACK_INTERVAL)
            return;
        g_context->CopyResource(staging, ctx->analysisBuffer);
        ctx->analysisReadbackPending = true;
        ctx->analysisLastReadbackQueued = now;
        return;   // the copy is not done yet: map it on a later call
    }

    D3D11_MAPPED_SUBRESOURCE mapped;
    HRESULT hr = g_context->Map(staging, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped);
    if (hr == DXGI_ERROR_WAS_STILL_DRAWING) return;   // try again next iteration
    ctx->analysisReadbackPending = false;
    if (FAILED(hr)) return;

    // Read uint array and convert to AnalysisResult
    uint32_t* data = (uint32_t*)mapped.pData;
    AnalysisResult result = {};

    result.peakNits = *(float*)&data[0];
    result.minNits = *(float*)&data[1];
    float sumNits = *(float*)&data[2];
    result.totalPixels = data[3];
    result.pixelsRec709 = data[4];
    result.pixelsP3Only = data[5];
    result.pixelsRec2020Only = data[6];
    result.pixelsOutOfGamut = data[7];
    result.pixelsClipBlack = data[8];
    result.pixelsClipWhite = data[9];
    result.histogram[0] = data[10];
    result.histogram[1] = data[11];
    result.histogram[2] = data[12];
    result.histogram[3] = data[13];
    result.histogram[4] = data[14];
    result.minNonZeroNits = *(float*)&data[15];
    result.peakRgbNits = *(float*)&data[analysis_slot::PeakRgb];
    float sumRgbNits = *(float*)&data[analysis_slot::SumRgb];

    g_context->Unmap(staging, 0);

    // Calculate derived values
    if (result.totalPixels > 0) {
        result.avgNits = sumNits / (float)result.totalPixels;
        result.avgRgbNits = sumRgbNits / (float)result.totalPixels;
    }

    // Session maximums, as CTA-861.3 defines them: MaxCLL = max over frames of the max(R,G,B) peak,
    // MaxFALL = max over frames of the frame-average max(R,G,B). (Were luminance Y: a saturated red or
    // blue highlight read up to 4.7x / 14x low.)
    if (result.peakRgbNits > ctx->sessionMaxCLL) {
        ctx->sessionMaxCLL = result.peakRgbNits;
    }
    if (result.avgRgbNits > ctx->sessionMaxFALL) {
        ctx->sessionMaxFALL = result.avgRgbNits;
    }

    // Store latest result
    ctx->analysisResult = result;

    // Get tonemap settings from render thread's live data (not startup snapshot)
    // ctx->hdrColorCorrection is updated by UpdateColorCorrectionLive, same data the shader uses
    float referencePeak = 1000.0f;  // Standard HDR reference level for APL when tonemapping disabled
    const auto& tonemap = ctx->hdrColorCorrection.tonemap;
    bool tmEnabled = ctx->isHDREnabled && tonemap.enabled;
    bool tmDynamic = tonemap.dynamicPeak;
    float tmSourcePeak = tonemap.sourcePeakNits > 0.0f ? tonemap.sourcePeakNits : 10000.0f;
    float tmTargetPeak = tonemap.targetPeakNits > 0.0f ? tonemap.targetPeakNits : 1000.0f;
    if (!tonemap.dynamicPeak && tonemap.sourcePeakNits > 0.0f) {
        referencePeak = tonemap.sourcePeakNits;
    }

    // Compute and pass frame timing stats
    ComputeFrameTimingStats(ctx);
    ctx->frameTimingStats.compositorClockAvailable = (g_pfnWaitForCompositorClock != nullptr);

    // SPSC handoff: skip if GUI hasn't consumed previous data (prevents torn reads)
    if (g_analysisDataReady.load(std::memory_order_acquire)) return;

    // Queue data for UI thread (offloads formatting from render thread)
    g_pendingAnalysis.result = result;
    g_pendingAnalysis.isHDR = ctx->isHDREnabled;
    g_pendingAnalysis.targetPeak = referencePeak;
    g_pendingAnalysis.sessionMaxCLL = ctx->sessionMaxCLL;
    g_pendingAnalysis.sessionMaxFALL = ctx->sessionMaxFALL;
    g_pendingAnalysis.tonemapEnabled = tmEnabled;
    g_pendingAnalysis.tonemapDynamic = tmDynamic;
    g_pendingAnalysis.tonemapSourcePeak = tmSourcePeak;
    g_pendingAnalysis.tonemapTargetPeak = tmTargetPeak;
    g_pendingAnalysis.detectedPeak = ctx->detectedPeakNits;
    g_pendingAnalysis.frameTiming = ctx->frameTimingStats;
    g_analysisDataReady.store(true, std::memory_order_release);

    // Post message to trigger UI update on window's thread
    HWND postHwnd = g_analysisHwnd.load(std::memory_order_acquire);
    if (postHwnd) PostMessage(postHwnd, WM_UPDATE_ANALYSIS, 0, 0);
}
