// DesktopLUT - osd.cpp
// On-screen display notification

#include "osd.h"
#include "globals.h"

static HFONT g_osdFont = nullptr;
static UINT g_osdFontDpi = 0;

static UINT OsdDpiForMonitor(HMONITOR hMon, HWND hwnd) {
    // Use GetDpiForWindow after positioning, or GetDpiForMonitor if available via shcore;
    // since the OSD window is PerMonitorV2, moving it onto the target monitor updates GetDpiForWindow.
    (void)hMon;
    UINT dpi = hwnd ? GetDpiForWindow(hwnd) : 0;
    return dpi ? dpi : 96;
}

static void EnsureOsdFont(UINT dpi) {
    if (g_osdFont && g_osdFontDpi == dpi) return;
    if (g_osdFont) {
        DeleteObject(g_osdFont);
        g_osdFont = nullptr;
    }
    g_osdFont = CreateFont(MulDiv(24, (int)dpi, 96), 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
    g_osdFontDpi = dpi;
}

LRESULT CALLBACK OSDWndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);

        // Get window text
        wchar_t text[64];
        GetWindowText(hwnd, text, 64);

        // Get client rect
        RECT rc;
        GetClientRect(hwnd, &rc);

        // Fill background with dark semi-transparent color
        HBRUSH bgBrush = CreateSolidBrush(RGB(32, 32, 32));
        FillRect(hdc, &rc, bgBrush);
        DeleteObject(bgBrush);

        // Draw border
        HPEN borderPen = CreatePen(PS_SOLID, 1, RGB(80, 80, 80));
        HPEN oldPen = (HPEN)SelectObject(hdc, borderPen);
        HBRUSH oldBrush = (HBRUSH)SelectObject(hdc, GetStockObject(NULL_BRUSH));
        Rectangle(hdc, 0, 0, rc.right, rc.bottom);
        SelectObject(hdc, oldPen);
        SelectObject(hdc, oldBrush);
        DeleteObject(borderPen);

        // Draw text
        SetBkMode(hdc, TRANSPARENT);
        SetTextColor(hdc, RGB(255, 255, 255));
        HFONT oldFont = (HFONT)SelectObject(hdc, g_osdFont);
        DrawText(hdc, text, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        SelectObject(hdc, oldFont);

        EndPaint(hwnd, &ps);
        return 0;
    }
    }
    return DefWindowProc(hwnd, msg, wParam, lParam);
}

void ShowOSD(const wchar_t* text, HMONITOR targetMon) {
    if (!g_osdHwnd || !g_gui.hwndMain) return;

    // Pick the target monitor: explicit monitor first, else foreground window (non-minimized), else mouse cursor.
    HMONITOR hMon = targetMon;
    if (!hMon) {
        HWND fg = GetForegroundWindow();
        if (fg && !IsIconic(fg)) {
            hMon = MonitorFromWindow(fg, MONITOR_DEFAULTTOPRIMARY);
        } else {
            POINT pt = {};
            hMon = GetCursorPos(&pt) ? MonitorFromPoint(pt, MONITOR_DEFAULTTOPRIMARY)
                                     : MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
        }
    }
    MONITORINFO mi = { sizeof(mi) };
    RECT work = { 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN) };
    if (hMon && GetMonitorInfoW(hMon, &mi)) work = mi.rcWork;

    // Move onto target monitor (without showing) so GetDpiForWindow reflects its DPI
    SetWindowPos(g_osdHwnd, nullptr, work.left, work.top, 0, 0,
        SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    const UINT dpi = OsdDpiForMonitor(hMon, g_osdHwnd);
    EnsureOsdFont(dpi);

    // Update text
    SetWindowText(g_osdHwnd, text);

    // Calculate size based on text
    HDC hdc = GetDC(g_osdHwnd);
    HFONT oldFont = (HFONT)SelectObject(hdc, g_osdFont);
    SIZE textSize = {};
    GetTextExtentPoint32(hdc, text, (int)wcslen(text), &textSize);
    SelectObject(hdc, oldFont);
    ReleaseDC(g_osdHwnd, hdc);

    int padding = MulDiv(20, (int)dpi, 96);
    int width = textSize.cx + padding * 2;
    int height = textSize.cy + padding;

    // Position in bottom-right corner of the active monitor's work area (clears taskbar on any edge)
    int marginX = MulDiv(40, (int)dpi, 96);
    int marginY = MulDiv(40, (int)dpi, 96);
    int x = work.right - width - marginX;
    int y = work.bottom - height - marginY;

    SetWindowPos(g_osdHwnd, HWND_TOPMOST, x, y, width, height, SWP_SHOWWINDOW | SWP_NOACTIVATE);
    InvalidateRect(g_osdHwnd, nullptr, TRUE);

    // Timer on GUI window — always valid, always on the GUI thread
    KillTimer(g_gui.hwndMain, OSD_TIMER_ID);
    SetTimer(g_gui.hwndMain, OSD_TIMER_ID, OSD_DURATION_MS, nullptr);
}

void RequestShowOSD(const wchar_t* message) {
    HWND hwnd = g_gui.hwndMain;
    if (!hwnd) return;
    // Allocate a copy — the receiving WndProc will free it
    wchar_t* copy = _wcsdup(message);
    if (!copy) return;
    if (!PostMessage(hwnd, WM_SHOW_OSD, 0, reinterpret_cast<LPARAM>(copy))) {
        free(copy);  // PostMessage failed (window destroyed), don't leak
    }
}

void HideOSD() {
    if (g_osdHwnd) {
        ShowWindow(g_osdHwnd, SW_HIDE);
    }
    if (g_gui.hwndMain) {
        KillTimer(g_gui.hwndMain, OSD_TIMER_ID);
    }
}

bool CreateOSDWindow(HINSTANCE hInstance) {
    WNDCLASSEX wcOSD = { sizeof(WNDCLASSEX) };
    wcOSD.lpfnWndProc = OSDWndProc;
    wcOSD.hInstance = hInstance;
    wcOSD.lpszClassName = g_osdClassName;
    wcOSD.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    RegisterClassEx(&wcOSD);

    // Create cached font (reused by WM_PAINT and ShowOSD)
    if (!g_osdFont) {
        g_osdFont = CreateFont(24, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
            DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
            CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_DONTCARE, L"Segoe UI");
    }

    g_osdHwnd = CreateWindowEx(
        WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
        g_osdClassName, L"",
        WS_POPUP,
        0, 0, 200, 50,
        nullptr, nullptr, hInstance, nullptr);

    if (!g_osdHwnd) return false;

    // Set window opacity (slightly transparent background) and exclude from Desktop Duplication capture
    SetLayeredWindowAttributes(g_osdHwnd, 0, 230, LWA_ALPHA);
    SetWindowDisplayAffinity(g_osdHwnd, WDA_EXCLUDEFROMCAPTURE);

    return true;
}

void DestroyOSDFont() {
    if (g_osdFont) {
        DeleteObject(g_osdFont);
        g_osdFont = nullptr;
        g_osdFontDpi = 0;
    }
}
