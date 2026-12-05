// DesktopLUT - main.cpp
// Entry point only

#include "types.h"
#include "globals.h"
#include "gui.h"
#include "crash_handler.h"
#include "uninstall_win.h"
#include "actions/logcap.h"
#include <objbase.h>
#include <shellapi.h>

namespace {

struct ComScope {
    bool init = false;
    ComScope() { init = SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)); }
    ~ComScope() { if (init) CoUninitialize(); }
    ComScope(const ComScope&) = delete;
    ComScope& operator=(const ComScope&) = delete;
};

// Verify that a candidate existing-instance PID is an elevated DesktopLUT process before granting
// AllowSetForegroundWindow or posting control messages.
bool IsTrustedExistingInstance(DWORD pid) {
    if (!pid) return false;
    HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!hProc) return false;

    bool trusted = false;
    HANDLE hToken = nullptr;
    if (OpenProcessToken(hProc, TOKEN_QUERY, &hToken)) {
        TOKEN_ELEVATION elev{};
        DWORD len = 0;
        if (GetTokenInformation(hToken, TokenElevation, &elev, sizeof(elev), &len) && elev.TokenIsElevated) {
            wchar_t selfPath[32768]{};
            wchar_t otherPath[32768]{};
            DWORD selfLen = _countof(selfPath);
            DWORD otherLen = _countof(otherPath);
            if (QueryFullProcessImageNameW(GetCurrentProcess(), 0, selfPath, &selfLen) &&
                QueryFullProcessImageNameW(hProc, 0, otherPath, &otherLen)) {
                // Accept exact same executable path, or same basename ("DesktopLUT.exe") for upgrade/uninstall.
                const wchar_t* sSlash = wcsrchr(selfPath, L'\\');
                const wchar_t* oSlash = wcsrchr(otherPath, L'\\');
                const wchar_t* sName = sSlash ? sSlash + 1 : selfPath;
                const wchar_t* oName = oSlash ? oSlash + 1 : otherPath;
                trusted = (_wcsicmp(selfPath, otherPath) == 0) || (_wcsicmp(sName, oName) == 0);
            }
        }
        CloseHandle(hToken);
    }
    CloseHandle(hProc);
    return trusted;
}

std::wstring SingleInstanceMutexName() {
    DWORD sessionId = 0;
    if (ProcessIdToSessionId(GetCurrentProcessId(), &sessionId)) {
        // Global\ requires SeCreateGlobalPrivilege (administrators/services), preventing
        // unprivileged same-session processes from squatting the single-instance mutex.
        return L"Global\\DesktopLUT_SingleInstance_" + std::to_wstring(sessionId);
    }
    return L"Global\\DesktopLUT_SingleInstance_Mutex";
}

}  // namespace

// A switch on the command line: /name, -name or --name, any case.
static bool HasSwitch(const wchar_t* name) {
    int argc = 0;
    LPWSTR* argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) return false;
    bool found = false;
    for (int i = 1; i < argc && !found; i++) {
        const wchar_t* a = argv[i];
        if (a[0] == L'-' && a[1] == L'-') a += 2;
        else if (a[0] == L'/' || a[0] == L'-') a += 1;
        else continue;
        found = _wcsicmp(a, name) == 0;
    }
    LocalFree(argv);
    return found;
}

// ============================================================================
// Entry Point (Windows subsystem)
// ============================================================================

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance, LPWSTR lpCmdLine, int nCmdShow) {
    (void)hInstance; (void)hPrevInstance; (void)lpCmdLine; (void)nCmdShow;

    // Restrict dynamic DLL loading strictly to System32 (paired with /DEPENDENTLOADFLAG:0x800).
    // DesktopLUT.exe never loads local DLLs into its own process (DwmHook.dll is injected into dwm.exe by path).
    SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32);

    // Remove everything acts on the real PC only from this process (the test exe links the same code, never this).
    uninst::ArmRealRun();

    // Minidump on any crash / std::terminate (crashdumps\ next to the exe).
    InstallCrashHandler();

    // Initialize COM for DirectComposition and shell APIs (uninitialized cleanly on exit).
    ComScope com;

    // `/uninstall [/quiet]`: remove everything DesktopLUT changed outside its folder (uninstall_win.h), no window.
    const bool uninstall = HasSwitch(L"uninstall");
    const bool quiet = HasSwitch(L"quiet");

    // Single instance check - prevent multiple copies from running
    const std::wstring mutexName = SingleInstanceMutexName();
    g_singleInstanceMutex = CreateMutexW(nullptr, TRUE, mutexName.c_str());
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        HWND existingWnd = FindWindowW(L"DesktopLUT_GUI", L"DesktopLUT");
        DWORD pid = 0;
        if (existingWnd) GetWindowThreadProcessId(existingWnd, &pid);
        const bool trustedExisting = existingWnd && IsTrustedExistingInstance(pid);
        if (uninstall) {
            // The running instance holds the hook and the profiles, and would put back what this removes: it exits
            // first (its ordered teardown, as the tray's Exit), then this process owns the mutex and goes on.
            const UINT exitMsg = uninst::ExitForUninstallMessage();
            if (trustedExisting && exitMsg) PostMessageW(existingWnd, exitMsg, 0, 0);
            const DWORD w = g_singleInstanceMutex ? WaitForSingleObject(g_singleInstanceMutex, 60000) : WAIT_FAILED;
            if (w != WAIT_OBJECT_0 && w != WAIT_ABANDONED) {
                if (g_singleInstanceMutex) CloseHandle(g_singleInstanceMutex);
                return uninst::ReportOtherInstanceRunning(quiet);
            }
            const int code = uninst::RunCommandLine(quiet);
            ReleaseMutex(g_singleInstanceMutex);
            CloseHandle(g_singleInstanceMutex);
            return code;
        }
        // Another instance is running: ask its hub (a hidden window) to show the interface, a separate window only
        // it knows about. This process was just launched by the user, so it may hand the foreground on.
        if (trustedExisting) {
            if (pid) AllowSetForegroundWindow(pid);
            const UINT showUi = RegisterWindowMessageW(DESKTOPLUT_SHOW_UI_MESSAGE);
            if (showUi) PostMessageW(existingWnd, showUi, 0, 0);   // never shown itself: the hub has nothing to show
        }
        if (g_singleInstanceMutex) CloseHandle(g_singleInstanceMutex);
        return 0;
    }

    if (uninstall) {
        const int code = uninst::RunCommandLine(quiet);
        if (g_singleInstanceMutex) {
            ReleaseMutex(g_singleInstanceMutex);
            CloseHandle(g_singleInstanceMutex);
        }
        return code;
    }

    logcap::Install();   // the diagnostic log for the Events page, before anything else writes
    int result = RunGUI();
    if (g_singleInstanceMutex) {
        ReleaseMutex(g_singleInstanceMutex);
        CloseHandle(g_singleInstanceMutex);
    }
    return result;
}
