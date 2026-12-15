// DesktopLUT - dwm_inject.cpp
// DWM Hook DLL injection/uninjection — native C++ port of dwm_lut_fixed Injector.cs

#include "dwm_inject.h"
#include "../shared/dwm_hook_config.h"
#include "../shared/dwm_hook_host_alive.h"
#include "../shared/dwm_hook_unload.h"
#include "../shared/fald_panel_live.h"
#include "../shared/fald_d3d.h"    // FaldAdapterKeyFromAdapter: the conv auto-tune's adapter key
#include "../shared/fald_shader.h"   // FaldZoneSlices: the hook refuses a lattice it cannot sweep
#include "globals.h"
#include "gui.h"
#include "mhc_preview.h"   // MhcPreviewHolds
#include "mhc_fallback.h"  // ResolveMhcStandingDisplay
#include "fald.h"
#include "lut.h"   // LoadLUT + SerializeBinaryLut: the staged LUT is the host's parse
#include "../shared/dwm_hook_lut_bin.h"   // the staged LUT's format and name (.dlut)
#include "dwmcore_scan.h"   // the pre-flight: the hook's anchor patterns in the on-disk dwmcore
#include "../shared/dwm_hook_paths.h"
#include "../shared/dwm_hook_security.h"
#include "dwm_hook_staging.h"   // the hook folder (%ProgramData%\DesktopLUT) and the by-handle file operations

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <tlhelp32.h>
#include <aclapi.h>                    // SetSecurityInfo: our DACL on a named object an older version made
#include <sddl.h>                      // ConvertSidToStringSidW: dwm.exe's account in the log
#include <dxgi1_6.h>
#include <dwmapi.h>                    // DwmFlush: the FALD settle kicker's composition pacing
#pragma comment(lib, "dwmapi.lib")
#include <iostream>
#include <string>
#include <vector>
#include <cmath>
#include <mutex>
#include <atomic>
#include <cstdio>
#include <cctype>
#include <fstream>
#include <iterator>
#include <memory>
#include <thread>
#include <algorithm>

static std::recursive_mutex g_dwmInjectMutex;

// The staging set of the last successful InjectDwmHook (DwmHookResidentWith). Under g_dwmInjectMutex.
// Invalidated by every inject attempt (until it succeeds) and every uninject. A FALD panel file delivered live
// (DeliverDwmHookFaldPanel) updates its entry: the set keeps describing what the resident hook holds.
static std::vector<DwmHookMonitorLUT> g_injectedSet;
static bool g_injectedSetValid = false;
// This process loaded DwmHook.dll into a dwm.exe and has not ejected it since. The heartbeat (IsDwmHookActive) is gone
// as soon as the DLL reverts itself (it could not render, shared/dwm_hook_host_alive.h) while its module, its
// handles on the shared memory and this process's hook services are still there: a Stop ejects that too
// (DwmHookMayBeResident).
static std::atomic<bool> g_hookDllLoadedByUs{ false };

// The FALD panel files of the resident hook, per (position, mode): staged at the last injection (gen 0) or delivered
// live since (dwm_hook_config.h, "FALD panel file live delivery"). Under g_dwmInjectMutex. Reset by every injection
// (the DLL starts over from the staged files) and when the shared memory closes. What the hook HOLDS follows its
// verdicts (FaldPanelTrack, shared/fald_panel_live.h); what the host WANTS there is the file it staged or sent last.
struct HookFaldPanel {
    int left = 0, top = 0;
    bool hdr = false;
    FaldPanelTrack track;                       // held / base / sent file + the hook's verdict on the last delivery
    std::wstring wantPath;                      // the file staged or sent last ("" = none wanted any more: inert)
    unsigned long long wantSize = 0, wantMtime = 0;   // its stamp, taken BEFORE it was read (a later write re-delivers)
    bool wantStampValid = false;
    uint64_t wantHash = 0;                      // its content (a touch-only mtime change re-delivers nothing)
    bool wantHashValid = false;
    unsigned long long badSize = 0, badMtime = 0;   // a re-export the host refused (not re-read until it changes)
    bool badValid = false;
    unsigned badPolls = 0;                      // polls that found that same refused stamp (warned once)
    bool badWarned = false;
    HANDLE section = nullptr;                   // the last delivery's section: kept open for the DLL's verdicts
    DwmHookFaldPanelBlob* view = nullptr;
    bool fallbackOwed = false;                  // a failed delivery: the re-injection the old path would have done
    uint32_t epoch = 0;                         // any change of this entry (the async re-export poll re-validates)
};
static std::vector<HookFaldPanel> g_hookFaldPanels;
static uint32_t g_faldPanelGenCounter = 0;      // host-wide, never 0 on the wire (section names carry our pid too)
static uint32_t g_faldPanelEpoch = 0;
static FaldPanelFallbackGuard g_faldPanelFallbacks;   // one fallback re-injection per failed file stamp, ever

static void CloseHookFaldPanelSection(HookFaldPanel& e) {
    if (e.view) { UnmapViewOfFile(e.view); e.view = nullptr; }
    if (e.section) { CloseHandle(e.section); e.section = nullptr; }
}

static void ResetHookFaldPanels() {
    for (HookFaldPanel& e : g_hookFaldPanels) CloseHookFaldPanelSection(e);
    g_hookFaldPanels.clear();
    g_faldPanelEpoch++;   // a poll in flight sees every entry as changed
}

static HookFaldPanel* FindHookFaldPanel(int left, int top, bool hdr) {
    for (HookFaldPanel& e : g_hookFaldPanels)
        if (e.left == left && e.top == top && e.hdr == hdr) return &e;
    return nullptr;
}

static HookFaldPanel& HookFaldPanelAt(int left, int top, bool hdr) {
    if (HookFaldPanel* e = FindHookFaldPanel(left, top, hdr)) return *e;
    HookFaldPanel e;
    e.left = left; e.top = top; e.hdr = hdr;
    e.epoch = ++g_faldPanelEpoch;
    g_hookFaldPanels.push_back(e);
    return g_hookFaldPanels.back();
}

// The injected set names, for (left, top) and `hdr`, the panel file the hook holds there. An entry left with no file at
// all stages nothing: DwmHookStagingSetsEqual treats it as absent. g_dwmInjectMutex held.
static void SetInjectedFaldPath(int left, int top, bool hdr, const std::wstring& path) {
    DwmHookMonitorLUT* entry = nullptr;
    for (DwmHookMonitorLUT& e : g_injectedSet)
        if (e.left == left && e.top == top) { entry = &e; break; }
    if (!entry) {
        if (path.empty()) return;
        DwmHookMonitorLUT e;
        e.left = left; e.top = top;
        g_injectedSet.push_back(e);
        entry = &g_injectedSet.back();
    }
    (hdr ? entry->hdrFaldPath : entry->sdrFaldPath) = path;
}

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

static std::wstring GetLastErrorString()
{
    DWORD err = GetLastError();
    if (err == 0) return L"";

    LPWSTR buf = nullptr;
    DWORD len = FormatMessageW(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, err, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT),
        reinterpret_cast<LPWSTR>(&buf), 0, nullptr);

    std::wstring msg;
    if (len > 0 && buf) {
        msg.assign(buf, len);
        // Trim trailing \r\n
        while (!msg.empty() && (msg.back() == L'\r' || msg.back() == L'\n'))
            msg.pop_back();
    }
    LocalFree(buf);

    return msg + L" (error " + std::to_wstring(err) + L")";
}

// Find all PIDs for a process by name (case-insensitive).
static std::vector<DWORD> FindProcessesByName(const wchar_t* name)
{
    std::vector<DWORD> pids;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return pids;

    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);

    if (Process32FirstW(snap, &pe)) {
        do {
            if (_wcsicmp(pe.szExeFile, name) == 0)
                pids.push_back(pe.th32ProcessID);
        } while (Process32NextW(snap, &pe));
    }

    CloseHandle(snap);
    return pids;
}

// Get the directory of the running executable (handles paths > MAX_PATH).
static std::wstring GetExeDirectory()
{
    DWORD bufSize = MAX_PATH;
    std::wstring path(bufSize, L'\0');
    for (;;) {
        DWORD len = GetModuleFileNameW(nullptr, path.data(), bufSize);
        if (len == 0) return {};
        if (len < bufSize) {
            path.resize(len);
            break;
        }
        // Buffer too small — double and retry
        bufSize *= 2;
        path.resize(bufSize);
    }
    auto pos = path.find_last_of(L"\\/");
    if (pos != std::wstring::npos)
        path.resize(pos + 1);
    return path;
}

// The staged files no longer get a DACL of their own: they live in the hook folder (dwm_hook_staging.h), whose
// inheritable ACEs give SYSTEM and Administrators full control and the Window Manager group read + execute (the
// DLL's own hook\ subfolder: modify). Up to 3.0.0 every staged file got a NULL DACL in %SystemRoot%\Temp — writable by
// every local user between the copy and dwm.exe's LoadLibraryW. (bbc4643 had tried SYSTEM + Administrators only:
// dwm.exe runs as Window Manager\DWM-<n>, neither of those, and could not load the DLL. The group grant is what it
// was missing.)

// A named object of the hook, created with its descriptor (shared/dwm_hook_security.h). An object of that name that
// already existed is used only when SYSTEM, Administrators or a Window Manager account made it (an older host or DLL
// of ours); one anybody else made first is closed and refused (nullptr). An existing one of ours gets our DACL (an
// older version made it with a NULL DACL). `created` (optional): this call made it.
template <typename CreateFn>
static HANDLE CreateHookObject(DwmHookObjectKind kind, const wchar_t* what, CreateFn create, bool* existed = nullptr)
{
    if (existed) *existed = false;
    DwmHookSd sd;
    if (!DwmHookObjectSd(sd, kind, DwmHookSidAdministrators())) {
        std::wcerr << L"[DWM Hook] " << what << L": security descriptor not built (" << GetLastError() << L")" << std::endl;
        return nullptr;
    }
    HANDLE h = create(sd.Attributes());
    if (!h && GetLastError() == ERROR_INVALID_OWNER) {
        // Unelevated test harness (split token cannot set Administrators as explicit owner): fall back to default owner.
        if (DwmHookObjectSd(sd, kind, nullptr))
            h = create(sd.Attributes());
    }
    if (!h) return nullptr;
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        if (existed) *existed = true;
        if (!DwmHookHandleOwnerTrusted(h)) {
            std::wcerr << L"[DWM Hook] " << what << L": the name was taken by another account — not used" << std::endl;
            CloseHandle(h);
            SetLastError(ERROR_ACCESS_DENIED);
            return nullptr;
        }
        SetSecurityInfo(h, SE_KERNEL_OBJECT, DACL_SECURITY_INFORMATION | PROTECTED_DACL_SECURITY_INFORMATION, nullptr,
                        nullptr, (PACL)sd.acl, nullptr);   // best effort; handles opened before keep their rights
        SetLastError(ERROR_ALREADY_EXISTS);
    }
    return h;
}

// A named object the DLL made, opened by the host: only when its owner is SYSTEM, Administrators or a Window Manager
// account (an event of that name anybody else created would make the host believe a hook is there).
static bool OpenDllObjectTrusted(const wchar_t* name)
{
    HANDLE h = OpenEventW(SYNCHRONIZE | READ_CONTROL, FALSE, name);
    if (!h) return false;
    const bool trusted = DwmHookHandleOwnerTrusted(h);
    CloseHandle(h);
    return trusted;
}

// RAII guard to ensure RevertToSelf() is always called on scope exit.
struct SystemImpersonationGuard {
    bool active = false;
    ~SystemImpersonationGuard() { if (active) RevertToSelf(); }
    void engage() { active = true; }
    void disengage() { if (active) { RevertToSelf(); active = false; } }
};

// Elevate the current thread to SYSTEM by impersonating lsass.exe's token.
//
// Why SYSTEM: dwm.exe (Window Manager\DWM-<n>) is not ours to open. Its process DACL grants SYSTEM and its own
// account, so an elevated administrator's OpenProcess(PROCESS_ALL_ACCESS) on it — needed for VirtualAllocEx /
// WriteProcessMemory / CreateRemoteThread (LoadLibraryW, FreeLibrary) and the module snapshot — needs either SYSTEM or
// an ENABLED SeDebugPrivilege. This code has done the former since the first injector (ported from dwm_lut's
// Injector.cs, 8e48718); it never enables SeDebugPrivilege. The September 2026 audit (F04.3, decision D8) recommends
// SeDebugPrivilege + a direct OpenProcess instead — lsass token theft trips EDR heuristics and breaks where LSA
// protection (RunAsPPL) refuses the token — but that is not verified on 25H2 yet, and nothing in the hook folder needs
// it: the folder and every file in it are made by the host as ITSELF (the impersonation is dropped for that part of
// InjectDwmHook), so the token is used only while dwm.exe is opened and its threads are created. Not removed on a
// guess: replacing it needs the on-target check the audit names (hardware test plan, sec-staging report).
static bool IsSystem32Image(HANDLE hProcess, const wchar_t* exeName)
{
    wchar_t sysDir[MAX_PATH]{};
    const UINT sysLen = GetSystemDirectoryW(sysDir, MAX_PATH);
    if (sysLen == 0 || sysLen >= MAX_PATH) return false;
    std::wstring expected = std::wstring(sysDir, sysLen) + L"\\" + exeName;

    wchar_t name[MAX_PATH * 2]{};
    DWORD size = _countof(name);
    if (!QueryFullProcessImageNameW(hProcess, 0, name, &size)) return false;
    return _wcsicmp(name, expected.c_str()) == 0;
}

static std::wstring ElevateToSystem()
{
    // Find real %SystemRoot%\System32\lsass.exe in Session 0 (never trust a decoy lsass.exe).
    auto pids = FindProcessesByName(L"lsass.exe");
    if (pids.empty())
        return L"Failed to find lsass.exe process";

    HANDLE hProcess = nullptr;
    for (DWORD pid : pids) {
        DWORD sessionId = (DWORD)-1;
        if (!ProcessIdToSessionId(pid, &sessionId) || sessionId != 0) continue;
        HANDLE cand = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (!cand) continue;
        if (IsSystem32Image(cand, L"lsass.exe")) {
            hProcess = cand;
            break;
        }
        CloseHandle(cand);
    }
    if (!hProcess)
        return L"Failed to open System32\\lsass.exe: " + GetLastErrorString();

    HANDLE hToken = nullptr;
    if (!OpenProcessToken(hProcess, TOKEN_DUPLICATE | TOKEN_IMPERSONATE | TOKEN_QUERY, &hToken)) {
        std::wstring err = L"Failed to open lsass process token: " + GetLastErrorString();
        CloseHandle(hProcess);
        return err;
    }
    CloseHandle(hProcess);

    // Explicitly duplicate to SecurityImpersonation level for full SYSTEM access
    HANDLE hDupToken = nullptr;
    if (!DuplicateTokenEx(hToken, TOKEN_ALL_ACCESS, nullptr,
                          SecurityImpersonation, TokenImpersonation, &hDupToken)) {
        std::wstring err = L"Failed to duplicate SYSTEM token: " + GetLastErrorString();
        CloseHandle(hToken);
        return err;
    }
    CloseHandle(hToken);

    if (!SetThreadToken(nullptr, hDupToken)) {
        std::wstring err = L"Failed to set impersonation token: " + GetLastErrorString();
        CloseHandle(hDupToken);
        return err;
    }
    CloseHandle(hDupToken);

    // Verify we're SYSTEM by checking the token SID (locale-independent).
    // GetUserName() returns localized account names on non-English Windows,
    // but the SYSTEM SID (S-1-5-18) is always the same.
    {
        HANDLE hThreadToken = nullptr;
        if (!OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &hThreadToken)) {
            RevertToSelf();
            return L"Failed to open thread token for SYSTEM check: " + GetLastErrorString();
        }

        BYTE tokenUserBuf[256]{};
        DWORD needed = 0;
        BOOL ok = GetTokenInformation(hThreadToken, TokenUser, tokenUserBuf, sizeof(tokenUserBuf), &needed);
        CloseHandle(hThreadToken);

        if (!ok) {
            RevertToSelf();
            return L"Failed to get token user info: " + GetLastErrorString();
        }

        SID_IDENTIFIER_AUTHORITY ntAuth = SECURITY_NT_AUTHORITY;
        PSID systemSid = nullptr;
        if (!AllocateAndInitializeSid(&ntAuth, 1, SECURITY_LOCAL_SYSTEM_RID,
                                       0, 0, 0, 0, 0, 0, 0, &systemSid)) {
            RevertToSelf();
            return L"Failed to create SYSTEM SID: " + GetLastErrorString();
        }

        PSID tokenSid = reinterpret_cast<TOKEN_USER*>(tokenUserBuf)->User.Sid;
        bool isSystem = EqualSid(tokenSid, systemSid);
        FreeSid(systemSid);

        if (!isSystem) {
            RevertToSelf();
            return L"Impersonation succeeded but token is not SYSTEM";
        }
    }

    return {};
}

// Read a whole file (sharing reads and writes, so a writer is never blocked by us). `error` = the Win32 error of a
// failure (ERROR_SHARING_VIOLATION / ERROR_LOCK_VIOLATION: someone is writing it — try again later, not a bad file).
static bool ReadWholeFile(const std::wstring& path, std::vector<char>& out, DWORD* error,
                          unsigned long long maxBytes = DWM_HOOK_FALD_PANEL_MAX_BYTES)
{
    if (error) *error = 0;
    out.clear();
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE) { if (error) *error = GetLastError(); return false; }
    LARGE_INTEGER size = {};
    bool ok = GetFileSizeEx(f, &size) != 0 && size.QuadPart > 0 && (unsigned long long)size.QuadPart <= maxBytes;
    if (!ok && error) *error = GetLastError() ? GetLastError() : ERROR_FILE_INVALID;
    if (ok) {
        out.resize((size_t)size.QuadPart);
        DWORD got = 0;
        ok = ReadFile(f, out.data(), (DWORD)out.size(), &got, nullptr) != 0 && got == out.size();
        if (!ok && error) *error = GetLastError() ? GetLastError() : ERROR_HANDLE_EOF;
    }
    CloseHandle(f);
    if (!ok) out.clear();
    return ok;
}

static bool IsTransientFileError(DWORD error)
{
    return error == ERROR_SHARING_VIOLATION || error == ERROR_LOCK_VIOLATION || error == ERROR_ACCESS_DENIED;
}

// Does dwm.exe's token carry the Window Manager group (S-1-5-90-0), enabled? 1 = yes, 0 = no, -1 = unreadable.
// `account` = its user SID as text (for the log). The hook folder grants that group; this turns a LoadLibraryW that
// could only fail into a plain reason.
static int DwmTokenInWindowManagerGroup(HANDLE hProcess, std::wstring& account)
{
    account = L"(unknown account)";
    HANDLE tok = nullptr;
    if (!OpenProcessToken(hProcess, TOKEN_QUERY, &tok)) return -1;
    int result = -1;
    BYTE userBuf[SECURITY_MAX_SID_SIZE + sizeof(TOKEN_USER)] = {};
    DWORD needed = 0;
    if (GetTokenInformation(tok, TokenUser, userBuf, sizeof(userBuf), &needed)) {
        LPWSTR s = nullptr;
        if (ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(userBuf)->User.Sid, &s) && s) {
            account = s;
            LocalFree(s);
        }
    }
    needed = 0;
    GetTokenInformation(tok, TokenGroups, nullptr, 0, &needed);
    if (needed > 0 && needed < 1024 * 1024) {
        std::vector<BYTE> buf(needed);
        if (GetTokenInformation(tok, TokenGroups, buf.data(), needed, &needed)) {
            const TOKEN_GROUPS* g = reinterpret_cast<const TOKEN_GROUPS*>(buf.data());
            result = 0;
            for (DWORD i = 0; i < g->GroupCount; i++) {
                if ((g->Groups[i].Attributes & SE_GROUP_ENABLED) && !(g->Groups[i].Attributes & SE_GROUP_USE_FOR_DENY_ONLY) &&
                    EqualSid(g->Groups[i].Sid, DwmHookSidWindowManagers())) {
                    result = 1;
                    break;
                }
            }
        }
    }
    CloseHandle(tok);
    return result;
}

// Verify an opened process handle is the real %SystemRoot%\System32\dwm.exe running in the Window Manager
// group (guards against PID reuse and unprivileged decoy processes named dwm.exe).
static bool IsProcessDwm(HANDLE hProcess)
{
    if (!IsSystem32Image(hProcess, L"dwm.exe")) return false;
    std::wstring account;
    return DwmTokenInWindowManagerGroup(hProcess, account) == 1;
}

// Cached DXGI monitor info — refreshed on InjectDwmHook and InvalidateDxgiMonitorCache.
// Must be accessed under g_dwmInjectMutex.
// rotation: DXGI_MODE_ROTATION (desktop orientation); a FALD view's exempt rects are mirrored for an upside-down monitor.
struct DxgiMonInfo { int left, top, w, h, bpc; bool hdr; float refreshMs; int rotation = 0; };
static std::vector<DxgiMonInfo> g_cachedDxgiMons;
static bool g_dxgiCacheValid = false;

// The monitor's exact refresh period (ms) from DisplayConfig: the target's vSyncFreq, the same rational Desktop
// Duplication's ModeDesc.RefreshRate reports to the overlay path (capture.cpp frameTimeExactMs). The hook's FALD panel
// clock (temporal mode 3) runs its refresh grid on it. 0 = unknown (the clock then seeds every run: stateless).
static float RefreshPeriodMsAt(int left, int top)
{
    UINT32 nPaths = 0, nModes = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &nPaths, &nModes) != ERROR_SUCCESS) return 0.0f;
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(nPaths);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(nModes);
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &nPaths, paths.data(), &nModes, modes.data(), nullptr) != ERROR_SUCCESS)
        return 0.0f;
    for (UINT32 i = 0; i < nPaths; i++) {
        const auto& path = paths[i];
        const UINT32 si = path.sourceInfo.modeInfoIdx, ti = path.targetInfo.modeInfoIdx;
        if (si >= nModes || ti >= nModes) continue;
        if (modes[si].infoType != DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE || modes[ti].infoType != DISPLAYCONFIG_MODE_INFO_TYPE_TARGET) continue;
        const POINTL pos = modes[si].sourceMode.position;
        if (pos.x != left || pos.y != top) continue;
        const DISPLAYCONFIG_RATIONAL v = modes[ti].targetMode.targetVideoSignalInfo.vSyncFreq;
        if (v.Numerator == 0 || v.Denominator == 0) return 0.0f;
        return static_cast<float>(1000.0 * v.Denominator / v.Numerator);
    }
    return 0.0f;
}

// One-shot DXGI enumeration — creates a fresh factory and walks adapters+outputs.
// Separated from EnumerateDxgiMonitors so the caching layer can retry on transients.
static std::vector<DxgiMonInfo> DoDxgiEnumerateOnce()
{
    std::vector<DxgiMonInfo> result;
    IDXGIFactory1* factory = nullptr;
    if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory)))) {
        IDXGIAdapter1* adapter = nullptr;
        for (UINT ai = 0; factory->EnumAdapters1(ai, &adapter) == S_OK; ai++) {
            IDXGIOutput* output = nullptr;
            for (UINT oi = 0; adapter->EnumOutputs(oi, &output) == S_OK; oi++) {
                IDXGIOutput6* output6 = nullptr;
                if (SUCCEEDED(output->QueryInterface(__uuidof(IDXGIOutput6), reinterpret_cast<void**>(&output6)))) {
                    DXGI_OUTPUT_DESC1 desc1;
                    if (SUCCEEDED(output6->GetDesc1(&desc1))) {
                        DxgiMonInfo mi;
                        mi.left = desc1.DesktopCoordinates.left;
                        mi.top = desc1.DesktopCoordinates.top;
                        mi.w = desc1.DesktopCoordinates.right - desc1.DesktopCoordinates.left;
                        mi.h = desc1.DesktopCoordinates.bottom - desc1.DesktopCoordinates.top;
                        mi.bpc = static_cast<int>(desc1.BitsPerColor);
                        mi.hdr = (desc1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
                        mi.refreshMs = RefreshPeriodMsAt(mi.left, mi.top);
                        mi.rotation = static_cast<int>(desc1.Rotation);
                        result.push_back(mi);
                    }
                    output6->Release();
                }
                output->Release();
                output = nullptr;
            }
            adapter->Release();
            adapter = nullptr;
        }
        factory->Release();
    }
    return result;
}

// Enumerate all DXGI monitors (creates fresh factory). Returns cached data if valid.
//
// Defensive retry: if a fresh enumeration reports fewer monitors than the last
// known-good snapshot, retry briefly before committing. Fullscreen video can
// transiently hide a monitor's output from DXGI (e.g., exclusive presentation,
// HDR mid-transition re-brokering). Retrying rides out sub-100ms glitches.
// If the shrink is genuine (monitor unplugged), retries will all agree and we
// commit the smaller set; the hook side has its own debounce as well.
static const std::vector<DxgiMonInfo>& EnumerateDxgiMonitors(bool forceRefresh = false)
{
    if (g_dxgiCacheValid && !forceRefresh)
        return g_cachedDxgiMons;

    const size_t lastKnownGood = g_cachedDxgiMons.size();
    std::vector<DxgiMonInfo> fresh = DoDxgiEnumerateOnce();

    if (lastKnownGood > 0 && fresh.size() < lastKnownGood) {
        for (int retry = 0; retry < 2 && fresh.size() < lastKnownGood; retry++) {
            Sleep(50);
            fresh = DoDxgiEnumerateOnce();
        }
        if (fresh.size() < lastKnownGood) {
            std::wcerr << L"[DWM Hook] DXGI enumeration shrank " << lastKnownGood
                       << L" -> " << fresh.size() << L" after retries, accepting" << std::endl;
        }
    }

    g_cachedDxgiMons = std::move(fresh);
    g_dxgiCacheValid = true;
    return g_cachedDxgiMons;
}

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

static const wchar_t* const kDllName   = L"DwmHook.dll";

bool DwmHookStagingSetsEqual(const std::vector<DwmHookMonitorLUT>& a, const std::vector<DwmHookMonitorLUT>& b)
{
    // An entry with no file stages nothing (a display whose only hook work is the tone mapper, or one whose panel
    // file was cleared): it is the same as no entry.
    auto stages = [](const DwmHookMonitorLUT& e) {
        return !e.sdrLutPath.empty() || !e.hdrLutPath.empty() || !e.sdrFaldPath.empty() || !e.hdrFaldPath.empty();
    };
    auto contains = [&](const std::vector<DwmHookMonitorLUT>& set, const DwmHookMonitorLUT& e) {
        for (const DwmHookMonitorLUT& o : set)
            if (stages(o) && o == e) return true;
        return false;
    };
    size_t na = 0, nb = 0;
    for (const DwmHookMonitorLUT& e : a) if (stages(e)) { na++; if (!contains(b, e)) return false; }
    for (const DwmHookMonitorLUT& e : b) if (stages(e)) { nb++; if (!contains(a, e)) return false; }
    return na == nb;
}

bool DwmHookResidentWith(const std::vector<DwmHookMonitorLUT>& monitors)
{
    std::lock_guard<std::recursive_mutex> lock(g_dwmInjectMutex);
    return g_injectedSetValid && DwmHookStagingSetsEqual(g_injectedSet, monitors) && IsDwmHookActive();
}

std::vector<DwmHookMonitorLUT> DwmHookInjectedSet(bool* valid)
{
    std::lock_guard<std::recursive_mutex> lock(g_dwmInjectMutex);
    if (valid) *valid = g_injectedSetValid;
    return g_injectedSetValid ? g_injectedSet : std::vector<DwmHookMonitorLUT>();
}

bool IsDwmHookActive()
{
    // Lightweight check: the injected DLL creates this named event on attach, and closes it when it unloads, when
    // its host is gone, or when it finds it cannot render (it then reverts itself and stays loaded, inert).
    // No SYSTEM elevation needed — just open, read its owner, close. The owner must be the DLL's account (a Window
    // Manager account) or SYSTEM / Administrators: an event of this name another account created first is no hook.
    return OpenDllObjectTrusted(L"Global\\DesktopLUT_DwmHook_Active");
}

bool DwmHookMayBeResident()
{
    return g_hookDllLoadedByUs.load() || IsDwmHookActive();
}

// The last InjectDwmHook failed because the hook folder could not be secured: a retry would find the same folder.
static std::atomic<bool> g_hookStagingRefused{ false };
bool DwmHookStagingRefused() { return g_hookStagingRefused.load(); }

// What an older DesktopLUT left in %SystemRoot%\Temp (dwm_hook_staging.h CleanLegacyHookTemp): DesktopLUT_* names and
// a DwmHook.dll whose bytes are ours, deleted by handle. Once per process once everything is gone; a DLL an older
// dwm.exe still maps cannot go yet and is tried again at the next injection or ejection. g_dwmInjectMutex held.
static bool g_legacyTempClean = false;
static void CleanLegacyHookTempOnce()
{
    if (g_legacyTempClean) return;
    const std::wstring temp = SystemTempFolder();
    if (temp.empty()) return;
    const std::vector<std::wstring> found = LegacyHookTempEntries(temp);
    std::vector<std::wstring> failed;
    CleanLegacyHookTemp(temp, &failed);
    for (const std::wstring& f : found) {
        const bool kept = std::find(failed.begin(), failed.end(), f) != failed.end();
        std::wcout << L"[DWM Hook] Old staging file " << f << (kept ? L": NOT deleted (in use?)" : L": deleted") << std::endl;
    }
    g_legacyTempClean = failed.empty();
}

// The staged DLL, once no dwm.exe maps it: deleted by handle in the checked hook folder (never made by this call).
static void DeleteStagedHookDll()
{
    HookFolder folder;
    bool notFound = false;
    const std::wstring why = OpenHookFolder(HookFolderLayoutUnder(ProgramDataFolder()), HookFolderPolicy::Product(),
                                            /*create=*/false, folder, &notFound);
    if (!why.empty()) {
        if (!notFound) std::wcerr << L"[DWM Hook] Staged DLL left in place: " << why << std::endl;
        return;
    }
    const DWORD e = DeleteChildAt(folder.root.get(), kDllName);
    if (e && e != ERROR_FILE_NOT_FOUND)
        std::wcerr << L"[DWM Hook] Staged DLL not deleted (error " << e << L"; still mapped by a dwm.exe?)" << std::endl;
}

// ---------------------------------------------------------------------------
// Host liveness for the DLL (shared/dwm_hook_host_alive.h)
// ---------------------------------------------------------------------------
// The DLL's host monitor thread blocks on a mutex this process owns for as long as it lives; the kernel abandons it
// when the process ends in any way, which wakes the DLL to revert the hook. The owner is a thread of its own, parked
// for good: a mutex belongs to a THREAD, and one owned by whichever thread happened to inject would be abandoned as
// soon as that thread ended. Created at the first injection, never released, never closed. Its DACL lets only the
// Window Manager group (the DLL) wait on it besides SYSTEM / Administrators: anyone who could wait on it could take it
// the moment this process ends and keep the hook from ever seeing its host gone (shared/dwm_hook_security.h).
static HANDLE g_hostAliveReady = nullptr;          // set once the owner thread knows whether it holds the mutex
static std::atomic<int> g_hostAliveHeld{ 0 };      // 1 = held for the life of the process, -1 = could not be taken

static DWORD WINAPI HostAliveOwnerThread(LPVOID)
{
    wchar_t name[96];
    DwmHookHostAliveMutexName(GetCurrentProcessId(), name, _countof(name));
    bool existed = false;
    HANDLE m = CreateHookObject(DwmHookObjectKind::HostAliveMutex, L"Host liveness mutex",
                                [&](SECURITY_ATTRIBUTES* sa) { return CreateMutexW(sa, TRUE, name); }, &existed);
    bool held = false;
    if (m) {
        if (existed) {
            // The name outlived a previous process of this pid (a DLL of that host still has it open; another
            // account's object was refused above): ours only if it can be taken now. Otherwise the DLL polls.
            const DWORD w = WaitForSingleObject(m, 0);
            held = (w == WAIT_OBJECT_0 || w == WAIT_ABANDONED);
        } else {
            held = true;
        }
    }
    g_hostAliveHeld.store(held ? 1 : -1);
    SetEvent(g_hostAliveReady);
    if (!held) {
        if (m) CloseHandle(m);
        return 0;
    }
    for (;;) Sleep(INFINITE);   // owns the mutex until the process ends; nothing ever wakes or stops this thread
}

bool EnsureDwmHookHostAlive()
{
    std::lock_guard<std::recursive_mutex> lock(g_dwmInjectMutex);   // one attempt at a time
    if (g_hostAliveHeld.load() > 0) return true;
    if (!g_hostAliveReady) g_hostAliveReady = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!g_hostAliveReady) return false;
    ResetEvent(g_hostAliveReady);
    g_hostAliveHeld.store(0);
    HANDLE t = CreateThread(nullptr, 0, HostAliveOwnerThread, nullptr, 0, nullptr);
    if (!t) {
        std::wcerr << L"[DWM Hook] Host liveness thread could not be started (" << GetLastError()
                   << L"): the hook polls for this process instead" << std::endl;
        return false;
    }
    CloseHandle(t);   // never joined: it parks until the process ends (or has already returned without the mutex)
    WaitForSingleObject(g_hostAliveReady, 5000);
    const bool held = g_hostAliveHeld.load() > 0;
    if (!held)
        std::wcerr << L"[DWM Hook] Host liveness mutex not held: the hook polls for this process instead" << std::endl;
    return held;
}

// ---------------------------------------------------------------------------
// Taking the DLL out of a dwm.exe (shared/dwm_hook_unload.h)
// ---------------------------------------------------------------------------
// DwmHook.dll in that dwm.exe, as far as its module list can be read. A snapshot taken while a module loads or
// unloads fails with ERROR_BAD_LENGTH (documented: take it again).
static DwmHookModule QueryHookModuleIn(DWORD pid, HMODULE* base = nullptr)
{
    if (base) *base = nullptr;
    for (int attempt = 0; attempt < 5; attempt++) {
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
        if (snap == INVALID_HANDLE_VALUE) {
            if (GetLastError() == ERROR_BAD_LENGTH) continue;
            return DwmHookModule::Unreadable;
        }
        MODULEENTRY32W me{};
        me.dwSize = sizeof(me);
        if (!Module32FirstW(snap, &me)) {
            CloseHandle(snap);
            return DwmHookModule::Unreadable;
        }
        DwmHookModule found = DwmHookModule::Gone;
        do {
            if (_wcsicmp(me.szModule, kDllName) == 0) {
                if (base) *base = me.hModule;
                found = DwmHookModule::Loaded;
                break;
            }
        } while (Module32NextW(snap, &me));
        CloseHandle(snap);
        return found;
    }
    return DwmHookModule::Unreadable;
}

// DwmHook.dll's base in that process, null when it is not loaded (or the module list cannot be read).
static HMODULE FindHookModuleIn(DWORD pid)
{
    HMODULE base = nullptr;
    return QueryHookModuleIn(pid, &base) == DwmHookModule::Loaded ? base : nullptr;
}

// An ejection left a DLL of ours loaded in a dwm.exe (it refused, or was not seen to go). It is inert and its
// heartbeat is closed, so IsDwmHookActive() says nothing about it. Cleared by the next ejection pass that finds
// every dwm.exe clean.
static std::atomic<bool> g_hookLeftLoaded{ false };
bool DwmHookLeftLoaded() { return g_hookLeftLoaded.load(); }

// One dwm.exe, our DLL at dllBase: out. Never a bare FreeLibrary on a DLL that can unload itself, and never a remote
// thread started inside the DLL: a thread of dwm.exe inside the hook while the image is unmapped crashes the
// compositor ("DwmHook.dll_unloaded", 2026-11-15). The host sets the DLL's request event; the DLL's own unload thread
// waits for dwm.exe's threads to leave, outside the loader lock, and frees the library itself, or keeps the DLL loaded
// (inert) and sets the busy event. What is true is read from the module list. Only a DLL without the event (an older
// one, hook level 0) gets the remote FreeLibrary it always got.
static DwmHookEject EjectDwmHookFrom(HANDLE hProcess, DWORD pid, HMODULE dllBase)
{
    wchar_t requestName[96], busyName[96];
    DwmHookUnloadRequestEventName(pid, requestName, _countof(requestName));
    DwmHookUnloadBusyEventName(pid, busyName, _countof(busyName));

    // A dwm.exe that has ended holds nothing of ours.
    const auto moduleNow = [&]() {
        return WaitForSingleObject(hProcess, 0) == WAIT_OBJECT_0 ? DwmHookModule::Gone : QueryHookModuleIn(pid);
    };
    const auto report = [pid](DwmHookEject result) {
        switch (result) {
        case DwmHookEject::Unloaded:
            std::wcout << L"[DWM Hook] DLL unloaded from PID " << pid << std::endl;
            break;
        case DwmHookEject::StillLoaded:
            std::wcerr << L"[DWM Hook] The DLL in PID " << pid << L" did not unload (a thread of dwm.exe is still "
                          L"inside it, see DesktopLUT_dwmhook.log): left loaded, inert" << std::endl;
            break;
        default:
            std::wcerr << L"Warning: the DLL in PID " << pid << L" was not seen to unload in time" << std::endl;
            break;
        }
        return result;
    };

    DwmHookEjectWait wait;
    auto openTrustedUnloadEvent = [](const wchar_t* name, DWORD access, DWORD& errOut) -> HANDLE {
        HANDLE h = OpenEventW(access | READ_CONTROL, FALSE, name);
        if (!h) { errOut = GetLastError(); return nullptr; }
        if (!DwmHookHandleOwnerTrusted(h)) {
            CloseHandle(h);
            errOut = ERROR_ACCESS_DENIED;
            return nullptr;
        }
        errOut = ERROR_SUCCESS;
        return h;
    };
    DWORD openError = ERROR_SUCCESS;
    HANDLE request = openTrustedUnloadEvent(requestName, EVENT_MODIFY_STATE, openError);
    if (!request) {
        // The module is there and its request event is not. That is an older DLL (or one without hooks) only if it
        // stays that way: a DLL in the last moment of its own unload has closed the event and is about to be gone,
        // and a FreeLibrary started now would run its detach under the thread that is unloading it.
        const ULONGLONG start = GetTickCount64();
        while (!request && GetTickCount64() - start < kDwmHookNoEventRecheckMs) {
            Sleep(kDwmHookUnloadPollMs);
            if (DwmHookEjectPoll(wait, moduleNow(), false) == DwmHookEjectStep::Unloaded)
                return report(DwmHookEject::Unloaded);
            request = openTrustedUnloadEvent(requestName, EVENT_MODIFY_STATE, openError);
        }
    }

    DwmHookEject result = DwmHookEject::Unknown;
    if (request) {
        DWORD busyErr = ERROR_SUCCESS;
        HANDLE busy = openTrustedUnloadEvent(busyName, EVENT_MODIFY_STATE | SYNCHRONIZE, busyErr);
        if (busy) ResetEvent(busy);   // a refusal of an earlier request is not this one's answer
        SetEvent(request);
        CloseHandle(request);
        wait = DwmHookEjectWait{};
        const ULONGLONG start = GetTickCount64();
        for (;;) {
            bool busySignalled = false;
            if (busy) busySignalled = WaitForSingleObject(busy, kDwmHookUnloadPollMs) == WAIT_OBJECT_0;
            else Sleep(kDwmHookUnloadPollMs);
            const DwmHookEjectStep step = DwmHookEjectPoll(wait, moduleNow(), busySignalled);
            if (step == DwmHookEjectStep::Unloaded) { result = DwmHookEject::Unloaded; break; }
            if (step == DwmHookEjectStep::StillLoaded) { result = DwmHookEject::StillLoaded; break; }
            if (GetTickCount64() - start >= kDwmHookUnloadHostMs) break;
            if (busySignalled) Sleep(kDwmHookUnloadPollMs);   // (signalled and the list says gone once: one more look)
        }
        if (busy) CloseHandle(busy);
        return report(result);
    }

    if (openError != ERROR_FILE_NOT_FOUND) {
        // The event may exist and not be ours to open: not a reason to unmap the DLL under its own threads.
        std::wcerr << L"[DWM Hook] The unload request event of PID " << pid << L" could not be opened (" << openError
                   << L"): the DLL stays" << std::endl;
        return report(DwmHookEject::Unknown);
    }
    HMODULE hK32 = GetModuleHandleW(L"kernel32.dll");
    FARPROC pFreeLibrary = hK32 ? GetProcAddress(hK32, "FreeLibrary") : nullptr;
    if (!pFreeLibrary) {
        std::wcerr << L"[DWM Hook] Cannot resolve FreeLibrary: the DLL in PID " << pid << L" stays" << std::endl;
        return DwmHookEject::Unknown;
    }
    std::wcout << L"[DWM Hook] The DLL in PID " << pid << L" takes no unload request (an older DLL, or one with "
                  L"no hooks): FreeLibrary" << std::endl;
    HANDLE hThread = CreateRemoteThread(hProcess, nullptr, 0, reinterpret_cast<LPTHREAD_START_ROUTINE>(pFreeLibrary),
                                        dllBase, 0, nullptr);
    if (!hThread) {
        std::wcerr << L"Warning: CreateRemoteThread (FreeLibrary) failed for PID " << pid << L": "
                   << GetLastErrorString() << std::endl;
        return DwmHookEject::Unknown;
    }
    const bool finished = WaitForSingleObject(hThread, 4000) == WAIT_OBJECT_0;
    CloseHandle(hThread);
    if (finished)
        result = moduleNow() == DwmHookModule::Loaded ? DwmHookEject::StillLoaded : DwmHookEject::Unloaded;
    return report(result);
}

static const wchar_t* const kHookStillLoadedError =
    L"The previous DWM hook could not be unloaded from the desktop compositor (it was still busy) and was left "
    L"switched off inside it.";

std::wstring InjectDwmHook(const std::vector<DwmHookMonitorLUT>& monitors, std::wstring* stagingWarning)
{
    // Pre-flight (dwmcore_scan.h): the path the DLL will take must find its anchor patterns in the on-disk dwmcore,
    // or the DLL would refuse to load inside dwm.exe (or load and not cover fullscreen windows). Then dwm.exe is not
    // touched at all. Read and scanned once per process; a file that cannot be read leaves the decision to the DLL.
    {
        const DwmHookPreflight& pf = DwmHookPreflightCheck();
        if (!pf.ok) {
            std::wcout << L"[DWM Hook] Pre-flight: the hook's anchor patterns are missing from dwmcore.dll — not injecting"
                       << std::endl;
            return DwmHookPreflightReason(pf);
        }
    }
    std::lock_guard<std::recursive_mutex> lock(g_dwmInjectMutex);
    g_injectedSetValid = false;   // whatever happens below, the old set no longer describes the hook
    g_hookStagingRefused = false;
    SystemImpersonationGuard impGuard;

    // --- Elevate to SYSTEM ---
    std::wcout << L"[DWM Hook] Elevating to SYSTEM..." << std::endl;
    std::wstring err = ElevateToSystem();
    if (!err.empty()) {
        std::wcout << L"[DWM Hook] SYSTEM elevation FAILED: " << err << std::endl;
        return err;
    }
    impGuard.engage();
    std::wcout << L"[DWM Hook] SYSTEM elevation OK" << std::endl;

    // --- Uninject if already loaded (handles stale injection from previous run) ---
    {
        auto dwmPids = FindProcessesByName(L"dwm.exe");
        bool stillLoaded = false;

        for (DWORD pid : dwmPids) {
            HMODULE dllBase = FindHookModuleIn(pid);
            if (dllBase) {
                std::wcout << L"[DWM Hook] Stale DLL found in PID " << pid << L", unloading first..." << std::endl;
                HANDLE hProc = OpenProcess(PROCESS_ALL_ACCESS, FALSE, pid);
                if (hProc) {
                    if (!IsProcessDwm(hProc)) {
                        std::wcerr << L"[DWM Hook] PID " << pid << L" is no longer dwm.exe, skipping stale cleanup" << std::endl;
                        CloseHandle(hProc);
                        continue;
                    }
                    if (EjectDwmHookFrom(hProc, pid, dllBase) != DwmHookEject::Unloaded) stillLoaded = true;
                    CloseHandle(hProc);
                }
            }
        }
        // A DLL that kept itself loaded (a thread of dwm.exe was still inside it) is inert, and nothing can be
        // staged over it: its file is mapped, and a second LoadLibrary of that path would only hand back the old
        // module. This injection fails; the caller's retry (the start's one retry, the watchdog) ejects again.
        g_hookLeftLoaded.store(stillLoaded);
        if (stillLoaded) {
            std::wcout << L"[DWM Hook] The previous DLL is still loaded - not injecting over it" << std::endl;
            return kHookStillLoadedError;
        }
    }

    // No DLL of ours is resident from here on: the FALD governors' status block starts empty (a block a crashed
    // dwm.exe left mid-write — odd version — would otherwise refuse every later write).
    ResetDwmHookFaldStatus();

    // From here to the remote LoadLibraryW this thread works as ITSELF (the elevated administrator), not as SYSTEM:
    // the hook folder is created with Administrators as its owner and nothing in it needs more (see ElevateToSystem).
    impGuard.disengage();

    // What an older version staged in %SystemRoot%\Temp (once per process; its DLL is unloaded above).
    CleanLegacyHookTempOnce();

    // --- The hook folder (dwm_hook_staging.h): made or checked, held for the whole injection ---
    const HookFolderPolicy policy = HookFolderPolicy::Product();
    HookFolder folder;
    {
        const std::wstring why = OpenHookFolder(HookFolderLayoutUnder(ProgramDataFolder()), policy, /*create=*/true, folder);
        if (!why.empty()) {
            g_hookStagingRefused = true;   // a retry finds the same folder: the caller falls back at once
            std::wcout << L"[DWM Hook] Hook folder refused: " << why << std::endl;
            return why + L"\n\nDesktopLUT does not stage the hook anywhere else. An administrator can delete that "
                         L"folder; DesktopLUT then creates it again.";
        }
    }
    const HookFolderLayout& layout = folder.layout;
    const std::wstring& dllDest = layout.dll;
    std::wcout << L"[DWM Hook] Hook folder: " << layout.root << L" (checked)" << std::endl;

    // luts\: made new for this injection (with its descriptor, in the same call), read by the DLL in DllMain, deleted
    // the moment the injection returns (whatever the outcome).
    HookDir luts, faldDir;
    struct LutsGuard {
        HANDLE root; HookDir* luts; HookDir* fald;
        ~LutsGuard() {
            fald->Close(); luts->Close();   // held without FILE_SHARE_DELETE: closed first
            const DWORD e = DeleteChildAt(root, DWM_HOOK_STAGE_SUBDIR_W);
            if (e && e != ERROR_FILE_NOT_FOUND)
                std::wcerr << L"[DWM Hook] WARNING: staging folder not deleted (error " << e << L")" << std::endl;
        }
    } lutsGuard{ folder.root.get(), &luts, &faldDir };
    {
        DWORD e = DeleteChildAt(folder.root.get(), DWM_HOOK_STAGE_SUBDIR_W);   // a crashed run's leftovers
        if (e && e != ERROR_FILE_NOT_FOUND)
            return L"The hook's staging folder " + layout.luts + L" could not be cleared (error " + std::to_wstring(e) + L")";
        bool created = false;
        std::wstring why = OpenHookFolderAt(folder.root.get(), DWM_HOOK_STAGE_SUBDIR_W, DwmHookFolderKind::ReadOnlyForDwm,
                                            policy, true, luts, &created);
        if (why.empty() && !created) why = L"it appeared again while it was being made";
        if (!why.empty()) return L"The hook's staging folder " + layout.luts + L" cannot be used: " + why;
    }
    std::wcout << L"[DWM Hook] LUT staging dir: " << layout.luts << std::endl;

    // FALD panel files live in a subdirectory of it (see the staging loop below); it inherits luts\'s ACEs. A failure
    // here is not fatal — the FALD layer simply stays off.
    {
        HANDLE h = INVALID_HANDLE_VALUE;
        const DWORD e = OpenChildAt(luts.get(), DWM_HOOK_FALD_SUBDIR_W, FILE_LIST_DIRECTORY | FILE_TRAVERSE | FILE_ADD_FILE,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE, kNtFileCreate, kNtDirectoryFile, h);
        if (e) std::wcerr << L"[DWM Hook] WARNING: Failed to create FALD staging dir (error " << e
                          << L"): the FALD layer stays off" << std::endl;
        else faldDir.reset(h);
    }

    // --- Stage DwmHook.dll ---
    // The bytes are read from the exe's folder and written as a NEW file into the checked folder; it inherits the
    // folder's ACEs. Then it is held open for reading without write or delete sharing until every LoadLibraryW is done:
    // what dwm.exe maps is exactly what was written.
    std::wstring dllSrc = GetExeDirectory() + kDllName;
    std::wcout << L"[DWM Hook] Staging DLL: " << dllSrc << L" -> " << dllDest << std::endl;

    // The most common failure here is the DLL simply not being present next to
    // DesktopLUT.exe — either the user downloaded only the .exe, or antivirus
    // quarantined DwmHook.dll (it injects into dwm.exe, which AV flags). Detect
    // that up front and return actionable guidance instead of a bare Win32 code.
    std::vector<char> dllBytes;
    {
        DWORD e = 0;
        if (!ReadWholeFile(dllSrc, dllBytes, &e, 64ull * 1024 * 1024)) {
            std::wcout << L"[DWM Hook] DwmHook.dll not read at " << dllSrc << L" (error " << e << L")" << std::endl;
            if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) {
                return L"DwmHook.dll was not found next to DesktopLUT.exe.\n\n"
                       L"Make sure both DesktopLUT.exe and DwmHook.dll from the release "
                       L"are in the same folder. If they are, your antivirus may have "
                       L"quarantined DwmHook.dll (it injects into dwm.exe, which AV often "
                       L"flags) — restore it and add an exclusion, or re-download the release.\n\n"
                       L"You can keep using overlay mode by turning off DWM Hook Mode in Settings.";
            }
            return L"Cannot read DwmHook.dll next to DesktopLUT.exe (error " + std::to_wstring(e) + L")";
        }
    }
    // The previous DLL may have left dwm.exe's module list a moment before its image was unmapped: retry briefly.
    {
        DWORD e = DeleteChildAt(folder.root.get(), kDllName);
        for (int attempt = 0; attempt < 10 && (e == ERROR_SHARING_VIOLATION || e == ERROR_USER_MAPPED_FILE || e == ERROR_ACCESS_DENIED); attempt++) {
            Sleep(50);
            e = DeleteChildAt(folder.root.get(), kDllName);
        }
        if (e && e != ERROR_FILE_NOT_FOUND) {
            std::wcout << L"[DWM Hook] Previous staged DLL not replaced (error " << e << L")" << std::endl;
            return L"The previous DwmHook.dll in " + layout.root + L" could not be replaced (error " + std::to_wstring(e) +
                   L"): a dwm.exe may still have it loaded";
        }
    }
    if (DWORD e = WriteNewChildAt(folder.root.get(), kDllName, dllBytes.data(), dllBytes.size())) {
        std::wcout << L"[DWM Hook] DLL staging FAILED (error " << e << L")" << std::endl;
        return L"Failed to stage DwmHook.dll in " + layout.root + L" (error " + std::to_wstring(e) + L")";
    }
    // RAII guard: delete the staged DLL on early exit (disarmed on successful injection). By handle, in the held folder.
    struct StagedDllGuard {
        HANDLE root = nullptr; HANDLE pin = INVALID_HANDLE_VALUE; bool active = false;
        ~StagedDllGuard() {
            if (pin != INVALID_HANDLE_VALUE) CloseHandle(pin);
            if (active) DeleteChildAt(root, kDllName);   // fails harmlessly while a dwm.exe has it mapped
        }
    } dllGuard;
    dllGuard.root = folder.root.get();
    dllGuard.active = true;
    if (DWORD e = OpenChildAt(folder.root.get(), kDllName, GENERIC_READ, FILE_SHARE_READ, kNtFileOpen, kNtNonDirectoryFile,
                              dllGuard.pin)) {
        return L"The staged DwmHook.dll could not be held for loading (error " + std::to_wstring(e) + L")";
    }
    std::wcout << L"[DWM Hook] DLL staged OK (" << dllBytes.size() << L" bytes)" << std::endl;

    // --- Stage LUTs with position-based names ---
    // Not the user's file: the host's own parse (LoadLUT), staged as raw floats (shared/dwm_hook_lut_bin.h). The
    // DLL's text parser is stricter (header first, unindented lines, no BOM) and silently skipped files the host
    // accepts, so an eeColor .txt or an indented .cube showed "Active" and applied nothing (T1.5); the binary form
    // also spares dwm.exe a text parse and the host a float-to-text pass, and holds the host's values bit for bit.
    // This is also the only place hook mode can reject a file: it is skipped and reported (stagingWarning).
    auto stageCube = [&](const std::wstring& src, const std::wstring& destName, const wchar_t* what) -> std::wstring {
        std::wcout << L"[DWM Hook] Staging " << what << L" LUT: " << src << std::endl;
        std::vector<float> data;
        int size = 0;
        if (!LoadLUT(src, data, size))
            return std::wstring(L"The ") + what + L" LUT is not a readable 3D LUT (.cube or eeColor .txt):\n" + src;
        const std::vector<unsigned char> bin = SerializeBinaryLut(data, size);
        if (bin.empty() || WriteNewChildAt(luts.get(), destName, bin.data(), bin.size()) != 0)
            return std::wstring(L"Could not stage the ") + what + L" LUT for the DWM hook: " + src;
        return {};
    };
    // The new DLL starts from the files staged below: every live delivery of the old one is over (generations 0).
    ResetHookFaldPanels();
    for (const auto& mon : monitors) {
        std::wstring posPrefix = std::to_wstring(mon.left) + L"_" + std::to_wstring(mon.top);

        for (int hdr = 0; hdr < 2; hdr++) {
            const std::wstring& src = hdr ? mon.hdrLutPath : mon.sdrLutPath;
            if (src.empty()) continue;
            std::wstring stageErr = stageCube(src, posPrefix + (hdr ? L"_hdr" DLUT_BIN_EXT_W : DLUT_BIN_EXT_W), hdr ? L"HDR" : L"SDR");
            if (!stageErr.empty()) {
                // Skip just this LUT: the other displays keep their cubes, the tonemapper and FALD
                // (failing the whole injection took every display's hook work down with one bad file).
                std::wcerr << L"[DWM Hook] " << stageErr << L" (skipped)" << std::endl;
                if (stagingWarning) {
                    if (!stagingWarning->empty()) *stagingWarning += L"\n\n";
                    *stagingWarning += stageErr;
                }
            }
        }

        // FALD panel parameter files go in their OWN subdirectory: AddLUTs hands every
        // non-directory file named "<int>_<int>..." to the LUT parser, and these are named the
        // same way. The DLL reads them at attach (LoadFaldPanelFiles).
        for (int hdr = 0; hdr < 2 && faldDir.valid(); hdr++) {
            const std::wstring& src = hdr ? mon.hdrFaldPath : mon.sdrFaldPath;
            if (src.empty()) continue;
            const std::wstring destName = posPrefix + (hdr ? L"_hdr.bin" : L".bin");
            std::wcout << L"[DWM Hook] Staging " << (hdr ? L"HDR" : L"SDR") << L" FALD panel file: pos("
                       << mon.left << L"," << mon.top << L") " << src << std::endl;
            // Stamp BEFORE the read: a write that lands after it is seen as a change and delivered live.
            unsigned long long stampSize = 0, stampMtime = 0;
            const bool stamped = FaldPanelFileStamp(src, stampSize, stampMtime);
            std::vector<char> staged;
            DWORD readErr = 0;
            if (!ReadWholeFile(src, staged, &readErr)) {
                std::wcerr << L"[DWM Hook] WARNING: Failed to read FALD panel file (error " << readErr << L")" << std::endl;
            } else if (DWORD e = WriteNewChildAt(faldDir.get(), destName, staged.data(), staged.size())) {
                std::wcerr << L"[DWM Hook] WARNING: Failed to stage FALD panel file (error " << e << L")" << std::endl;
            } else {
                HookFaldPanel& held = HookFaldPanelAt(mon.left, mon.top, hdr != 0);
                held.track.Stage(src);
                held.wantPath = src;
                held.wantSize = stampSize; held.wantMtime = stampMtime; held.wantStampValid = stamped;
                // The content the hook holds: exactly the bytes staged (what the DLL reads).
                held.wantHashValid = true;
                held.wantHash = FaldPanelContentHash(staged.data(), staged.size());
            }
        }
    }

    // --- Write monitor metadata for the DLL (DXGI can't run inside DWM) ---
    {
        // Force-refresh DXGI cache at injection time (fresh factory for accurate HDR state)
        const auto& mons = EnumerateDxgiMonitors(/*forceRefresh=*/true);

        std::string text = std::to_string(mons.size()) + "\n";
        for (const auto& mi : mons) {
            int hdr = mi.hdr ? 1 : 0;
            char line[128];
            snprintf(line, sizeof(line), "%d %d %d %d %d %d\n", mi.left, mi.top, mi.w, mi.h, mi.bpc, hdr);
            text += line;
            std::wcout << L"[DWM Hook] DXGI monitor: (" << mi.left << L"," << mi.top
                       << L") " << mi.w << L"x" << mi.h << L" bpc=" << mi.bpc
                       << L" hdr=" << hdr << std::endl;
        }
        if (WriteNewChildAt(luts.get(), DWM_HOOK_MONITORS_FILE_W, text.data(), text.size()) != 0)
            std::wcerr << L"[DWM Hook] WARNING: Failed to create monitors.dat" << std::endl;
    }

    // --- Write host PID for DLL-side orphan detection ---
    // With the liveness mutex held, the file says so and the DLL blocks on the mutex instead of reading the process
    // list every 5 s inside dwm.exe (shared/dwm_hook_host_alive.h). An older DLL reads the first line only.
    {
        const bool aliveMutex = EnsureDwmHookHostAlive();
        char text[64];
        const int n = DwmHookFormatHostPidFile(text, sizeof(text), GetCurrentProcessId(), aliveMutex);
        if (n > 0 && WriteNewChildAt(luts.get(), DWM_HOOK_HOST_PID_FILE_W, text, (size_t)n) == 0) {
            std::wcout << L"[DWM Hook] Host PID " << GetCurrentProcessId() << L" written to host.pid ("
                       << (aliveMutex ? L"liveness mutex held" : L"no liveness mutex: the hook polls") << L")" << std::endl;
        } else {
            std::wcerr << L"[DWM Hook] WARNING: Failed to create host.pid" << std::endl;
        }
    }

    // --- Create shared memory for live IPC (before injection so DLL can open in DLL_PROCESS_ATTACH) ---
    CreateDwmHookSharedMemory();
    // A mapping that outlived the previous DLL (the watchdog's re-injection after a DWM restart) still announces that
    // DLL's live panel deliveries: publish generation 0 everywhere before the new one attaches.
    UpdateDwmHookSharedConfig();

    // --- Inject into all dwm.exe processes ---
    // Resolve LoadLibraryW address (same virtual address in all processes due to kernel32 ASLR base sharing)
    HMODULE hKernel32 = GetModuleHandleW(L"kernel32.dll");
    if (!hKernel32) {
        return L"Failed to get kernel32.dll handle";
    }
    FARPROC pLoadLibraryW = GetProcAddress(hKernel32, "LoadLibraryW");
    if (!pLoadLibraryW) {
        return L"Failed to get LoadLibraryW address";
    }

    auto dwmPids = FindProcessesByName(L"dwm.exe");
    if (dwmPids.empty()) {
        std::wcout << L"[DWM Hook] No dwm.exe processes found!" << std::endl;
        return L"No dwm.exe processes found";   // (lutsGuard deletes the staging folder)
    }
    std::wcout << L"[DWM Hook] Found " << dwmPids.size() << L" dwm.exe process(es)" << std::endl;

    // --- SYSTEM again, only to open dwm.exe and create its threads (ElevateToSystem) ---
    err = ElevateToSystem();
    if (!err.empty()) {
        std::wcout << L"[DWM Hook] SYSTEM elevation FAILED: " << err << std::endl;
        return err;
    }
    impGuard.engage();

    bool anyFailed = false;
    int injectedCount = 0;
    std::wstring firstError;

    for (DWORD pid : dwmPids) {
        std::wcout << L"[DWM Hook] Injecting into dwm.exe PID " << pid << L"..." << std::endl;
        HANDLE hProcess = OpenProcess(PROCESS_ALL_ACCESS, FALSE, pid);
        if (!hProcess) {
            std::wcerr << L"Warning: Failed to open dwm.exe PID " << pid << L": " << GetLastErrorString() << std::endl;
            anyFailed = true;
            if (firstError.empty()) firstError = L"Failed to open dwm.exe PID " + std::to_wstring(pid) + L": " + GetLastErrorString();
            continue;
        }

        // Verify process is still System32\dwm.exe (guards against PID reuse after DWM restart)
        // before inspecting its token, so a missing Window Manager group produces an actionable error.
        if (!IsSystem32Image(hProcess, L"dwm.exe")) {
            std::wcerr << L"[DWM Hook] PID " << pid << L" is no longer System32\\dwm.exe, skipping" << std::endl;
            CloseHandle(hProcess);
            continue;
        }

        // The hook folder grants the Window Manager group (S-1-5-90-0), nothing else of dwm.exe's account: say so
        // plainly if this dwm.exe's token does not carry that group (its LoadLibraryW could only fail).
        {
            std::wstring account;
            const int wm = DwmTokenInWindowManagerGroup(hProcess, account);
            std::wcout << L"[DWM Hook] dwm.exe PID " << pid << L" runs as " << account << L": Window Manager group "
                       << (wm > 0 ? L"present" : wm == 0 ? L"ABSENT" : L"not readable") << std::endl;
            if (wm <= 0) {
                CloseHandle(hProcess);
                anyFailed = true;
                if (firstError.empty()) {
                    firstError = (wm == 0)
                        ? (L"dwm.exe (PID " + std::to_wstring(pid) + L", " + account + L") is not in the Window "
                           L"Manager group, the only account of it the hook folder lets read the DLL")
                        : (L"Could not inspect token for dwm.exe PID " + std::to_wstring(pid));
                }
                continue;
            }
        }

        // Allocate memory in dwm.exe for the wide DLL path string
        SIZE_T pathSize = (dllDest.size() + 1) * sizeof(wchar_t); // includes null terminator
        LPVOID remoteMem = VirtualAllocEx(hProcess, nullptr, pathSize,
                                          MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!remoteMem) {
            std::wcerr << L"Warning: VirtualAllocEx failed for PID " << pid << L": " << GetLastErrorString() << std::endl;
            CloseHandle(hProcess);
            anyFailed = true;
            if (firstError.empty()) firstError = L"VirtualAllocEx failed for dwm.exe PID " + std::to_wstring(pid);
            continue;
        }

        SIZE_T bytesWritten = 0;
        if (!WriteProcessMemory(hProcess, remoteMem, dllDest.c_str(), pathSize, &bytesWritten)) {
            std::wcerr << L"Warning: WriteProcessMemory failed for PID " << pid << L": " << GetLastErrorString() << std::endl;
            VirtualFreeEx(hProcess, remoteMem, 0, MEM_RELEASE);
            CloseHandle(hProcess);
            anyFailed = true;
            if (firstError.empty()) firstError = L"WriteProcessMemory failed for dwm.exe PID " + std::to_wstring(pid);
            continue;
        }

        // Create remote thread to call LoadLibraryW with the wide DLL path
        DWORD threadId = 0;
        HANDLE hThread = CreateRemoteThread(
            hProcess, nullptr, 0,
            reinterpret_cast<LPTHREAD_START_ROUTINE>(pLoadLibraryW),
            remoteMem, 0, &threadId);

        if (!hThread) {
            std::wcerr << L"Warning: CreateRemoteThread failed for PID " << pid << L": " << GetLastErrorString() << std::endl;
            VirtualFreeEx(hProcess, remoteMem, 0, MEM_RELEASE);
            CloseHandle(hProcess);
            anyFailed = true;
            if (firstError.empty()) firstError = L"CreateRemoteThread failed for dwm.exe PID " + std::to_wstring(pid);
            continue;
        }

        DWORD waitResult = WaitForSingleObject(hThread, 4000);

        if (waitResult == WAIT_TIMEOUT) {
            // The remote LoadLibraryW is still running (DllMain does real work), so remoteMem may still
            // be in use: hand the handles to a reaper that frees the page once that thread is done,
            // instead of leaking a committed page in dwm.exe on every timed-out injection.
            std::wcerr << L"Warning: Remote thread timed out for PID " << pid
                       << L", freeing its path buffer once it finishes" << std::endl;
            struct RemoteReap { HANDLE process; HANDLE thread; LPVOID mem; };
            auto* reap = new RemoteReap{ hProcess, hThread, remoteMem };
            HANDLE reaper = CreateThread(nullptr, 0, [](LPVOID p) -> DWORD {
                auto* r = static_cast<RemoteReap*>(p);
                if (WaitForSingleObject(r->thread, 120000) == WAIT_OBJECT_0)
                    VirtualFreeEx(r->process, r->mem, 0, MEM_RELEASE);
                CloseHandle(r->thread);
                CloseHandle(r->process);
                delete r;
                return 0;
            }, reap, 0, nullptr);
            if (reaper) {
                CloseHandle(reaper);
            } else {
                CloseHandle(hThread);   // cannot reap: leave the page (still in use), as before
                CloseHandle(hProcess);
                delete reap;
            }
            anyFailed = true;
            if (firstError.empty()) firstError = L"Remote LoadLibraryW thread timed out in dwm.exe PID " + std::to_wstring(pid);
            continue;
        }

        // Get exit code before closing handle (fallback verification)
        DWORD exitCode = 0;
        GetExitCodeThread(hThread, &exitCode);
        CloseHandle(hThread);

        // Wait for the DLL's attach worker thread (outside LdrpLoaderLock) to finish reading luts\
        // and installing hooks before lutsGuard deletes the staging folder.
        // The DLL signals AttachOk strictly before AttachDone on success, and leaves AttachOk
        // unsignaled on failure (signaling AttachDone only after teardown finishes).
        bool attachOk = false;
        if (exitCode != 0) {
            wchar_t doneName[96], okName[96];
            DwmHookAttachDoneEventName(pid, doneName, _countof(doneName));
            DwmHookAttachOkEventName(pid, okName, _countof(okName));
            HANDLE doneEvt = OpenEventW(SYNCHRONIZE | READ_CONTROL, FALSE, doneName);
            HANDLE okEvt = OpenEventW(SYNCHRONIZE | READ_CONTROL, FALSE, okName);
            const bool doneTrusted = doneEvt && DwmHookHandleOwnerTrusted(doneEvt);
            const bool okTrusted = okEvt && DwmHookHandleOwnerTrusted(okEvt);
            if (doneTrusted) {
                const DWORD wr = WaitForSingleObject(doneEvt, 8000);
                if (wr != WAIT_OBJECT_0) {
                    std::wcerr << L"[DWM Hook] Warning: attach worker wait timed out/failed for PID " << pid
                               << L" (result=" << wr << L")" << std::endl;
                } else if (okTrusted) {
                    attachOk = (WaitForSingleObject(okEvt, 0) == WAIT_OBJECT_0);
                }
            } else if (okTrusted) {
                attachOk = (WaitForSingleObject(okEvt, 0) == WAIT_OBJECT_0);
            }
            if (okEvt) CloseHandle(okEvt);
            if (doneEvt) CloseHandle(doneEvt);
        }

        // Verify DLL status: require positive attachOk from the worker thread (never infer success
        // from LoadLibraryW's exitCode alone, since DllMain returns TRUE before AttachWorkerBody runs).
        {
            auto checkModuleLoaded = [&](bool& snapOkOut) -> bool {
                snapOkOut = false;
                HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
                if (snap == INVALID_HANDLE_VALUE) return false;
                snapOkOut = true;
                bool found = false;
                MODULEENTRY32W me{};
                me.dwSize = sizeof(me);
                if (Module32FirstW(snap, &me)) {
                    do {
                        if (_wcsicmp(me.szModule, kDllName) == 0) {
                            found = true;
                            break;
                        }
                    } while (Module32NextW(snap, &me));
                }
                CloseHandle(snap);
                return found;
            };

            bool snapOk = false;
            bool dllFound = checkModuleLoaded(snapOk);
            // If attach succeeded and CreateToolhelp32Snapshot couldn't inspect dwm.exe under SYSTEM
            // impersonation, the trusted AttachOk event owned by dwm.exe proves the DLL attached cleanly.
            const bool verified = attachOk && (dllFound || !snapOk);

            if (!verified) {
                // On failed attach, wait briefly for FreeLibraryAndExitThread to unmap DwmHook.dll so
                // dllGuard can delete the staged copy cleanly.
                if (dllFound) {
                    for (int waitIter = 0; waitIter < 50 && dllFound; ++waitIter) {
                        Sleep(20);
                        dllFound = checkModuleLoaded(snapOk);
                    }
                }
                std::wcout << L"[DWM Hook] Attach failed in PID " << pid << L" (exitCode=0x"
                           << std::hex << exitCode << std::dec
                           << L", attachOk=" << (attachOk ? 1 : 0)
                           << L", dllFound=" << (dllFound ? 1 : 0) << L")" << std::endl;
                anyFailed = true;
                if (firstError.empty())
                    firstError = L"Failed to load or initialize DwmHook.dll in dwm.exe. "
                                 L"This probably means that a LUT file is malformed or that DWM got updated.";
            } else {
                g_hookDllLoadedByUs.store(true);
                ++injectedCount;
                std::wcout << L"[DWM Hook] DLL verified attached in PID " << pid << std::endl;
            }
        }

        VirtualFreeEx(hProcess, remoteMem, 0, MEM_RELEASE);
        CloseHandle(hProcess);
    }

    // The staging folder goes when this function returns (lutsGuard: the DLL read it during AttachWorkerBody).

    if (!anyFailed && injectedCount == 0) {
        anyFailed = true;
        firstError = L"No valid dwm.exe process was injected (PID exited or changed before injection)";
    }

    if (anyFailed) {
        // dllGuard will auto-delete the staged DLL on return
        std::wcout << L"[DWM Hook] Injection completed with errors: " << firstError << std::endl;
        return firstError;
    }

    // Injection succeeded — keep the staged DLL (dwm.exe has it loaded)
    dllGuard.active = false;
    std::wcout << L"[DWM Hook] Injection successful" << std::endl;
    g_injectedSet = monitors;
    g_injectedSetValid = true;
    // Twin panels: name them positively (identity beacon on the GUI thread) instead of
    // trusting the DLL's first-present order / persisted pins.
    if (g_gui.hwndMain) PostMessage(g_gui.hwndMain, WM_DWMHOOK_INJECTED, 0, 0);
    return {};
}

std::wstring UninjectDwmHook(bool keepOwnSession)
{
    std::lock_guard<std::recursive_mutex> lock(g_dwmInjectMutex);
    g_injectedSetValid = false;
    SystemImpersonationGuard impGuard;

    std::wcout << L"[DWM Hook] Uninjecting..." << std::endl;

    // Elevate to SYSTEM — required to open dwm.exe and enumerate its modules
    std::wstring elevErr = ElevateToSystem();
    if (!elevErr.empty()) {
        std::wcout << L"[DWM Hook] SYSTEM elevation failed for uninjection: " << elevErr << std::endl;
        return elevErr;
    }
    impGuard.engage();
    std::wcout << L"[DWM Hook] SYSTEM elevation OK (for uninjection)" << std::endl;

    auto dwmPids = FindProcessesByName(L"dwm.exe");
    if (dwmPids.empty()) {
        std::wcout << L"[DWM Hook] No dwm.exe processes found" << std::endl;
        g_hookDllLoadedByUs.store(false);
        return {};
    }

    bool anyFailed = false;
    bool anyStillLoaded = false;
    std::wstring firstError;
    DWORD ownSession = 0;
    const bool haveOwnSession = keepOwnSession && ProcessIdToSessionId(GetCurrentProcessId(), &ownSession);

    for (DWORD pid : dwmPids) {
        DWORD pidSession = 0;
        if (haveOwnSession && ProcessIdToSessionId(pid, &pidSession) && pidSession == ownSession) {
            // The remote unload waits for dwm.exe's threads (seconds at worst) — time the end-session budget does
            // not have, for a process that ends with the session anyway.
            std::wcout << L"[DWM Hook] Session ending: leaving PID " << pid << L" (ends with the session)" << std::endl;
            continue;
        }
        // Enumerate modules to find DwmHook.dll base address
        HMODULE dllBase = FindHookModuleIn(pid);
        if (!dllBase) {
            std::wcout << L"[DWM Hook] DwmHook.dll not found in PID " << pid << L", skipping" << std::endl;
            continue; // DLL not loaded in this dwm.exe instance
        }
        std::wcout << L"[DWM Hook] Found DwmHook.dll in PID " << pid << L", unloading..." << std::endl;

        HANDLE hProcess = OpenProcess(PROCESS_ALL_ACCESS, FALSE, pid);
        if (!hProcess) {
            std::wcerr << L"Warning: Failed to open dwm.exe PID " << pid << L" for uninjection: " << GetLastErrorString() << std::endl;
            anyFailed = true;
            if (firstError.empty()) firstError = L"Failed to open dwm.exe PID " + std::to_wstring(pid);
            continue;
        }

        // Verify process is still dwm.exe (guards against PID reuse after DWM restart)
        if (!IsProcessDwm(hProcess)) {
            std::wcerr << L"[DWM Hook] PID " << pid << L" is no longer dwm.exe, skipping uninject" << std::endl;
            CloseHandle(hProcess);
            continue;
        }

        if (EjectDwmHookFrom(hProcess, pid, dllBase) != DwmHookEject::Unloaded) {
            // Still loaded (a thread of dwm.exe would not leave it), but inert: hooks off, heartbeat closed. It
            // counts as a failed ejection, so g_hookDllLoadedByUs stays set and the next Stop or injection ejects again.
            anyFailed = true;
            anyStillLoaded = true;
            if (firstError.empty()) firstError = kHookStillLoadedError;
        }
        CloseHandle(hProcess);
    }

    g_hookLeftLoaded.store(anyStillLoaded);

    // Clean up shared memory and the staged DLL (as ourselves again: SYSTEM was for dwm.exe only).
    // A DLL that stayed loaded keeps its file mapped, so only delete when none stayed loaded.
    CloseDwmHookSharedMemory();
    impGuard.disengage();
    if (!anyStillLoaded) DeleteStagedHookDll();
    CleanLegacyHookTempOnce();

    if (anyFailed) {
        std::wcout << L"[DWM Hook] Uninjection completed with errors" << std::endl;
        return firstError;
    }

    std::wcout << L"[DWM Hook] Uninjection successful" << std::endl;
    if (!haveOwnSession) g_hookDllLoadedByUs.store(false);   // (a session end leaves its own dwm.exe's copy in place)
    return {};
}

// ---------------------------------------------------------------------------
// Shared memory IPC
// ---------------------------------------------------------------------------

static HANDLE g_sharedMemHandle = nullptr;
static DwmHookSharedConfig* g_sharedMemPtr = nullptr;
static size_t g_sharedMemBytes = 0;   // the mapped view: sizeof(DwmHookSharedConfigEx), or the head only
static uint32_t g_sharedMemVersion = 0;
// Live edit preview block (DwmHookMhcPreview): its own mapping beside the config.
static HANDLE g_mhcPreviewHandle = nullptr;
static DwmHookMhcPreview* g_mhcPreviewPtr = nullptr;
static uint32_t g_mhcPreviewVersion = 0;            // the block's seqlock
static uint32_t g_mhcPreviewGenCounter = 0;         // last generation written
static std::atomic<uint32_t> g_mhcPreviewPublished{ 0 };   // what the config carries (0 = no preview)
// The block the host wants on screen, kept across a shared-memory re-creation (a re-injection mid-edit, the watchdog
// after a DWM restart): without it the new mapping would carry no preview while scanout still runs the identity
// profile, and the display would show no profile at all.
static bool g_mhcPreviewWanted = false;
static int g_mhcPreviewWantedMonitor = -1;
static DwmHookMhcPreview g_mhcPreviewWantedBlock;   // magic/left/top/isHdr/lutSize/matrix/lut as last published
static uint32_t WriteWantedMhcPreviewBlock();   // below (PublishDwmHookMhcPreview)
// Standing MHC stages (DwmHookMhcStanding): their own mapping, like the preview block. The wanted set is kept across a
// shared-memory re-creation for the same reason (a re-injection must not leave the display without its calibration).
static HANDLE g_mhcStandHandle = nullptr;
static DwmHookMhcStanding* g_mhcStandPtr = nullptr;
static uint32_t g_mhcStandVersion = 0;              // the block's seqlock
static uint32_t g_mhcStandGenCounter = 0;           // last block generation written
static uint32_t g_mhcStandContentCounter = 0;       // last entry content generation handed out
static std::atomic<uint32_t> g_mhcStandPublished{ 0 };   // what the config carries (0 = no stage)
struct MhcStandWanted {
    bool used = false;
    DwmHookMhcStandingStage stage;
    int left = 0, top = 0;                          // where the monitor was when the entry was last written
    uint32_t contentGen = 0;
};
static MhcStandWanted g_mhcStandWanted[MAX_DWM_HOOK_MONITORS];   // index = the block's slot
// The live index of the display a stage was built for (g_monitorSettingsMutex held): mhc_fallback.h
// ResolveMhcStandingDisplay over the live displays' device paths.
static int ResolveMhcStandMonitor(const DwmHookMhcStandingStage& s) {
    const size_t n = std::min(g_gui.monitors.size(), g_gui.monitorSettings.size());
    std::vector<std::wstring> paths;
    paths.reserve(n);
    for (size_t i = 0; i < n; i++) paths.push_back(g_gui.monitorSettings[i].identity.devicePath);
    return ResolveMhcStandingDisplay(s.monitorIndex, s.devicePath, paths);
}
static uint32_t WriteWantedMhcStandingBlock();      // below (SetDwmHookMhcStanding)

static DwmHookTonemapCurve ConvertTonemapCurve(int curve) {
    switch (curve) {
        case 0:  return DWMHOOK_TONEMAP_BT2390;
        case 1:  return DWMHOOK_TONEMAP_SOFTCLIP;
        case 2:  return DWMHOOK_TONEMAP_REINHARD;
        case 3:  return DWMHOOK_TONEMAP_BT2446A;
        case 4:  return DWMHOOK_TONEMAP_HARDCLIP;
        default: return DWMHOOK_TONEMAP_BT2390;
    }
}

// ---------------------------------------------------------------------------
// FALD services for the hook (dwm_hook_config.h): the LED-lag settle kicker and priming requests
// ---------------------------------------------------------------------------
// One thread, three jobs, all driven by auto-reset events the DLL inside dwm.exe signals (SetEvent only):
//  * SETTLE (per monitor): the hook's LED-lag state still owes settle frames on that monitor. DWM presents nothing on a
//    static desktop, so the thread keeps DWM composing THAT monitor: it re-paints a 1 x 1 px, click-through, topmost
//    layered window at the monitor's top-left pixel once per composition (alpha alternating 1/255 and 2/255 black,
//    UpdateLayeredWindow, no WM_PAINT), and hides it once SETTLE has been quiet for FALD_KICK_QUIET_MS.
//  * CONTENT (per monitor): that monitor presented new content since the last composition — DWM is composing it
//    anyway, so no kick that tick. (Between content frames — 24 fps video on a 144 Hz panel — the kick DOES run: the
//    LED law advances every refresh; the overlay path re-runs its settle frames the same way.)
//  * PRIME: an enabled FALD monitor's clean copy is not primed; the GUI thread shows the full-screen recompose window
//    (RequestFaldFullRecompose, via WM_FALD_RECOMPOSE). Throttled here too.
// The DLL does not count a present whose dirty rects sit in a corner kick zone as new content. Topmost only while
// kicking; in hook mode nothing is in independent flip (DisableIndependentFlip), so no VRR path is disturbed. The
// thread pumps its messages on every iteration (hidden top-level windows still receive broadcasts). Pacing: a high-
// resolution timer at the fastest monitor's refresh period, with the stop event in the same wait (see the thread).
static const ULONGLONG FALD_KICK_QUIET_MS = 100;      // SETTLE silent this long: that monitor's session is over
static const ULONGLONG FALD_PRIME_MIN_GAP_MS = 1000;  // recompose requests at most this often
static const ULONGLONG FALD_KICK_ENUM_MS = 2000;      // monitor list refresh (events must exist before the DLL opens them)

struct FaldKickMonitor {
    POINT origin = {};
    HANDLE settle = nullptr, content = nullptr;
    HWND wnd = nullptr;
    ULONGLONG lastSettleMs = 0;
    bool shown = false;
};

static HANDLE g_faldPrimeEvent = nullptr;
static HANDLE g_faldKickStop = nullptr;
static HANDLE g_faldKickThread = nullptr;
// Parked while no monitor has the layer on: without it nothing signals SETTLE / CONTENT, so the thread keeps no
// monitor list (no kick windows, no events, no 2 s refresh) and blocks on stop / PRIME / wake only. PRIME stays
// served: the dynamic tone map's peak source asks for recompositions through it too (hook_render.cpp).
//  * g_faldKickWanted: some monitor's published faldFlags have the layer on (UpdateDwmHookSharedConfig, the only writer).
//  * g_faldKickWake (auto-reset): that changed. The thread re-reads it at once.
//  * g_faldKickArmed (manual-reset): the thread built its monitor list for the current "wanted" (the per-monitor
//    events exist). UpdateDwmHookSharedConfig waits for it, briefly, BEFORE it publishes a config that switches the
//    layer on: the DLL opens the events by name on its first run and retries only every 120 runs.
// The thread parks only after the layer has been off everywhere for FALD_KICK_PARK_LINGER_MS: the DLL debounces a
// mode flip over three config updates and may run the layer a few seconds longer than the config says.
static std::atomic<bool> g_faldKickWanted{ false };
static HANDLE g_faldKickWake = nullptr;
static HANDLE g_faldKickArmed = nullptr;
static const ULONGLONG FALD_KICK_PARK_LINGER_MS = 10000;
static const DWORD FALD_KICK_ARM_WAIT_MS = 250;

bool DwmHookConfigWantsFaldKicker(const DwmHookSharedConfig& cfg)
{
    const uint32_t n = cfg.numMonitors < MAX_DWM_HOOK_MONITORS ? cfg.numMonitors : MAX_DWM_HOOK_MONITORS;
    for (uint32_t i = 0; i < n; i++)
        if (DwmHookFaldEnabled(cfg.faldFlags[i])) return true;
    return false;
}

bool FaldKickerShouldPark(bool wanted, bool everWanted, unsigned long long msSinceWanted, unsigned long long lingerMs)
{
    if (wanted) return false;
    return !everWanted || msSinceWanted >= lingerMs;   // never on in this thread's life: parked from the start
}

static BOOL CALLBACK CollectMonitorOrigin(HMONITOR, HDC, LPRECT rc, LPARAM lp) {
    reinterpret_cast<std::vector<POINT>*>(lp)->push_back(POINT{ rc->left, rc->top });
    return TRUE;
}

static HANDLE CreateFaldEvent(const wchar_t* name) {
    // dwm.exe (Window Manager\DWM-n) opens it to SetEvent, and only that (EVENT_MODIFY_STATE); nobody else may signal it
    return CreateHookObject(DwmHookObjectKind::EventDllSignals, name, [&](SECURITY_ATTRIBUTES* sa) {
        return CreateEventW(sa, FALSE, FALSE, name);            // auto-reset, session namespace (Local\)
    });
}

// bits = the 1 x 1 DIB section selected into memDC: premultiplied black at `alpha`, written before every update.
static void FaldKickPaint(HWND w, POINT at, BYTE alpha, HDC screenDC, HDC memDC, DWORD* bits) {
    POINT src = { 0, 0 };
    SIZE sz = { DWM_HOOK_FALD_KICK_PX, DWM_HOOK_FALD_KICK_PX };
    BLENDFUNCTION bf = { AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
    if (bits) { *bits = (DWORD)alpha << 24; GdiFlush(); }
    UpdateLayeredWindow(w, screenDC, &at, &sz, memDC, &src, 0, &bf, ULW_ALPHA);
}

static void PumpThreadMessages() {
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
}

static DWORD WINAPI FaldSettleKickThread(LPVOID) {
    // Physical pixels: the kick pixel must land exactly on each monitor's top-left (a DPI-virtualised thread placed the
    // second monitor's window at (-3072,-170) = (-3840,-212) x 0.8 on HW 2026-09-21 — rounding can miss the monitor).
    SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    // Pacing: a high-resolution waitable timer at the fastest monitor's refresh period. NOT the compositor clock, which
    // only ticks while DWM has something to compose (HW 2026-09-21: during 24 fps video it woke only on content
    // frames, saw content every time and never kicked — the hook ran at 24 runs/s), and not DwmFlush (it can outlive
    // StopFaldSettleKicker's wait through a DWM restart). Kicking faster than a monitor refreshes is harmless: DWM
    // composes once per refresh.
    HANDLE paceTimer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!paceTimer) paceTimer = CreateWaitableTimerW(nullptr, FALSE, nullptr);
    double pacePeriodMs = 1000.0 / 60.0;

    WNDCLASSW wc = {};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = L"DesktopLUT_FaldSettleKick";
    RegisterClassW(&wc);   // fails harmlessly if already registered
    HDC screenDC = GetDC(nullptr);
    HDC memDC = CreateCompatibleDC(screenDC);
    BITMAPINFO bi = {};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader); bi.bmiHeader.biWidth = 1; bi.bmiHeader.biHeight = 1;
    bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(screenDC, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    HGDIOBJ oldBmp = bmp ? SelectObject(memDC, bmp) : nullptr;

    std::vector<FaldKickMonitor> mons;
    ULONGLONG lastEnumMs = 0, lastPrimeMs = 0;
    BYTE alpha = 1;
    auto closeMon = [](FaldKickMonitor& m) {
        if (m.wnd) DestroyWindow(m.wnd);
        if (m.settle) CloseHandle(m.settle);
        if (m.content) CloseHandle(m.content);
        m = FaldKickMonitor();
    };
    // the monitor list: one SETTLE / CONTENT event pair + one kick window per monitor origin
    auto refreshMonitors = [&]() {
        std::vector<POINT> origins;
        EnumDisplayMonitors(nullptr, nullptr, CollectMonitorOrigin, reinterpret_cast<LPARAM>(&origins));
        for (size_t i = 0; i < mons.size();) {
            bool alive = false;
            for (const POINT& o : origins) if (o.x == mons[i].origin.x && o.y == mons[i].origin.y) { alive = true; break; }
            if (alive) { i++; continue; }
            closeMon(mons[i]);
            mons.erase(mons.begin() + (ptrdiff_t)i);
        }
        for (const POINT& o : origins) {
            bool known = false;
            for (const FaldKickMonitor& m : mons) if (m.origin.x == o.x && m.origin.y == o.y) { known = true; break; }
            if (known || mons.size() >= 60) continue;           // (60 + stop + prime + wake stay inside MAXIMUM_WAIT_OBJECTS)
            FaldKickMonitor m;
            m.origin = o;
            wchar_t name[96];
            swprintf_s(name, DWM_HOOK_FALD_SETTLE_EVENT_FMT, (int)o.x, (int)o.y);
            m.settle = CreateFaldEvent(name);
            swprintf_s(name, DWM_HOOK_FALD_CONTENT_EVENT_FMT, (int)o.x, (int)o.y);
            m.content = CreateFaldEvent(name);
            m.wnd = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                                    wc.lpszClassName, L"", WS_POPUP, o.x, o.y, 1, 1, nullptr, nullptr, wc.hInstance, nullptr);
            if (!m.settle || !m.content || !m.wnd) { closeMon(m); continue; }
            mons.push_back(m);
        }
        double fastest = 0.0;                                          // the pacing period follows refresh changes
        for (const FaldKickMonitor& m : mons) {
            const float ms = RefreshPeriodMsAt((int)m.origin.x, (int)m.origin.y);
            if (ms > 1.0f && (fastest == 0.0 || ms < fastest)) fastest = ms;
        }
        pacePeriodMs = fastest > 0.0 ? fastest : 1000.0 / 60.0;
        lastEnumMs = GetTickCount64();
    };
    auto handlePrime = [&]() {
        const ULONGLONG now = GetTickCount64();
        if (now - lastPrimeMs < FALD_PRIME_MIN_GAP_MS) return;
        lastPrimeMs = now;
        if (g_gui.hwndMain) PostMessage(g_gui.hwndMain, WM_FALD_RECOMPOSE, 0, 0);
    };

    bool listed = false;                      // the monitor list is built (false while parked)
    bool everWanted = false;
    ULONGLONG lastWantedMs = 0;
    for (;;) {
        const ULONGLONG now = GetTickCount64();
        const bool wanted = g_faldKickWanted.load();
        if (wanted) { lastWantedMs = now; everWanted = true; }
        if (FaldKickerShouldPark(wanted, everWanted, now - lastWantedMs, FALD_KICK_PARK_LINGER_MS)) {
            // parked: no monitor has the layer on. Nothing to kick, nothing to refresh: block until that changes.
            if (listed) {
                for (FaldKickMonitor& m : mons) closeMon(m);
                mons.clear();
                listed = false;
            }
            HANDLE waits[3] = { g_faldKickStop, g_faldPrimeEvent, g_faldKickWake };
            const DWORD w = MsgWaitForMultipleObjectsEx(3, waits, INFINITE, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
            if (w == WAIT_OBJECT_0) break;                                   // stop
            if (w == WAIT_OBJECT_0 + 1) handlePrime();
            else if (w == WAIT_FAILED) Sleep(50);
            PumpThreadMessages();
            continue;
        }
        if (!listed || now - lastEnumMs > FALD_KICK_ENUM_MS) { refreshMonitors(); listed = true; }
        if (wanted) SetEvent(g_faldKickArmed);    // the events of every monitor exist now (see g_faldKickArmed)
        bool active = false;
        for (const FaldKickMonitor& m : mons) if (m.lastSettleMs && now - m.lastSettleMs < FALD_KICK_QUIET_MS) { active = true; break; }

        if (!active) {
            // idle: sleep on stop / prime / wake / every SETTLE event, pumping messages; wake at least for the list refresh
            HANDLE waits[MAXIMUM_WAIT_OBJECTS];
            DWORD n = 0;
            waits[n++] = g_faldKickStop;
            waits[n++] = g_faldPrimeEvent;
            waits[n++] = g_faldKickWake;
            for (const FaldKickMonitor& m : mons) waits[n++] = m.settle;
            const DWORD w = MsgWaitForMultipleObjectsEx(n, waits, (DWORD)FALD_KICK_ENUM_MS, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
            if (w == WAIT_OBJECT_0) break;                                   // stop
            if (w == WAIT_OBJECT_0 + 1) handlePrime();
            else if (w >= WAIT_OBJECT_0 + 3 && w < WAIT_OBJECT_0 + n) mons[w - WAIT_OBJECT_0 - 3].lastSettleMs = GetTickCount64();
            else if (w == WAIT_FAILED) Sleep(50);
            PumpThreadMessages();
            continue;
        }

        // kicking: one iteration per composition
        // one iteration per refresh of the fastest monitor (timer), or at once on stop
        if (paceTimer) {
            LARGE_INTEGER due; due.QuadPart = -(LONGLONG)(pacePeriodMs * 10000.0);   // relative, 100 ns units
            SetWaitableTimer(paceTimer, &due, 0, nullptr, nullptr, FALSE);
            HANDLE w2[2] = { g_faldKickStop, paceTimer };
            WaitForMultipleObjects(2, w2, FALSE, 100);
        } else {
            WaitForSingleObject(g_faldKickStop, (DWORD)(pacePeriodMs + 0.5));
        }
        if (WaitForSingleObject(g_faldKickStop, 0) == WAIT_OBJECT_0) break;  // stop
        if (WaitForSingleObject(g_faldPrimeEvent, 0) == WAIT_OBJECT_0) handlePrime();
        const ULONGLONG t = GetTickCount64();
        alpha = (BYTE)(3 - alpha);                                           // 1 <-> 2: a change DWM has to compose
        for (FaldKickMonitor& m : mons) {
            if (WaitForSingleObject(m.settle, 0) == WAIT_OBJECT_0) m.lastSettleMs = t;
            const bool contentArrived = (WaitForSingleObject(m.content, 0) == WAIT_OBJECT_0);
            const bool settling = m.lastSettleMs && (t - m.lastSettleMs < FALD_KICK_QUIET_MS);
            if (settling && !contentArrived) {
                FaldKickPaint(m.wnd, m.origin, alpha, screenDC, memDC, (DWORD*)bits);
                if (!m.shown) {
                    SetWindowPos(m.wnd, HWND_TOPMOST, m.origin.x, m.origin.y, 1, 1, SWP_NOACTIVATE | SWP_SHOWWINDOW);
                    m.shown = true;
                }
            } else if (!settling && m.shown) {
                ShowWindow(m.wnd, SW_HIDE);
                m.shown = false;
            }
        }
        PumpThreadMessages();
    }
    for (FaldKickMonitor& m : mons) closeMon(m);
    if (paceTimer) CloseHandle(paceTimer);
    if (oldBmp) SelectObject(memDC, oldBmp);
    if (bmp) DeleteObject(bmp);
    DeleteDC(memDC);
    ReleaseDC(nullptr, screenDC);
    return 0;
}

static void StartFaldSettleKicker() {
    if (g_faldKickThread) return;
    if (!g_faldPrimeEvent) g_faldPrimeEvent = CreateFaldEvent(DWM_HOOK_FALD_PRIME_EVENT);
    if (!g_faldKickStop) g_faldKickStop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!g_faldKickWake) g_faldKickWake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!g_faldKickArmed) g_faldKickArmed = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!g_faldPrimeEvent || !g_faldKickStop || !g_faldKickWake || !g_faldKickArmed) {
        std::wcerr << L"[DWM Hook] FALD service events could not be created: LED lag cannot settle and priming is not"
                      L" requested on a static desktop" << std::endl;
        return;
    }
    ResetEvent(g_faldKickStop);
    ResetEvent(g_faldKickArmed);
    g_faldKickThread = CreateThread(nullptr, 0, FaldSettleKickThread, nullptr, 0, nullptr);
    if (!g_faldKickThread)
        std::wcerr << L"[DWM Hook] FALD service thread could not be started: " << GetLastError() << std::endl;
}

static void StopFaldSettleKicker() {
    if (!g_faldKickThread) return;
    SetEvent(g_faldKickStop);
    // The thread only waits on the stop event (timer / timed / message waits), so it exits within a frame.
    // If it somehow does not, its handles stay open (leaked on purpose): closing them under a live thread would hand
    // it recycled handle values.
    if (WaitForSingleObject(g_faldKickThread, 5000) != WAIT_OBJECT_0) {
        std::wcerr << L"[DWM Hook] FALD service thread did not stop in 5 s: its handles are left open" << std::endl;
        CloseHandle(g_faldKickThread);
        g_faldKickThread = nullptr;
        g_faldKickStop = nullptr;
        g_faldPrimeEvent = nullptr;
        g_faldKickWake = nullptr;
        g_faldKickArmed = nullptr;
        return;
    }
    CloseHandle(g_faldKickThread);
    g_faldKickThread = nullptr;
    CloseHandle(g_faldKickStop); g_faldKickStop = nullptr;
    CloseHandle(g_faldPrimeEvent); g_faldPrimeEvent = nullptr;
    CloseHandle(g_faldKickWake); g_faldKickWake = nullptr;
    CloseHandle(g_faldKickArmed); g_faldKickArmed = nullptr;
}

// The published config switches the layer on / off somewhere (UpdateDwmHookSharedConfig, g_dwmInjectMutex held, BEFORE
// the config is written): wake the service thread, and when the layer comes on wait, briefly, until its per-monitor
// events exist. Without a thread (not started yet: it reads the flag when it starts) only the flag is kept.
static void SetFaldKickerWanted(bool wanted)
{
    if (g_faldKickWanted.load() == wanted) return;
    if (wanted && g_faldKickArmed) ResetEvent(g_faldKickArmed);
    g_faldKickWanted.store(wanted);
    if (!g_faldKickThread || !g_faldKickWake) return;
    SetEvent(g_faldKickWake);
    if (wanted && g_faldKickArmed && WaitForSingleObject(g_faldKickArmed, FALD_KICK_ARM_WAIT_MS) != WAIT_OBJECT_0)
        std::wcerr << L"[DWM Hook] FALD service thread not ready in " << FALD_KICK_ARM_WAIT_MS
                   << L" ms: the LED-lag settle kicks may start a moment late" << std::endl;
}

// The FALD governors' status block (dwm_hook_config.h DwmHookFaldStatus; the DLL writes, the host reads): created
// once and kept for the life of the process — never unmapped, so the readers (the interface, the pipe, the watchdog tick)
// need no lock against a close. The Window Manager group maps it read + write (shared/dwm_hook_security.h).
static std::atomic<DwmHookFaldStatus*> g_faldStatusPtr{ nullptr };
static HANDLE g_faldStatusHandle = nullptr;

static DwmHookFaldStatus* EnsureDwmHookFaldStatus() {   // g_dwmInjectMutex held
    DwmHookFaldStatus* b = g_faldStatusPtr.load();
    if (b) return b;
    g_faldStatusHandle = CreateHookObject(DwmHookObjectKind::SectionShared, L"FALD status block", [](SECURITY_ATTRIBUTES* sa) {
        return CreateFileMappingW(INVALID_HANDLE_VALUE, sa, PAGE_READWRITE, 0, sizeof(DwmHookFaldStatus),
                                  DWM_HOOK_FALD_STATUS_NAME);
    });
    if (!g_faldStatusHandle) return nullptr;
    b = static_cast<DwmHookFaldStatus*>(MapViewOfFile(g_faldStatusHandle, FILE_MAP_WRITE, 0, 0, sizeof(DwmHookFaldStatus)));
    if (!b) { CloseHandle(g_faldStatusHandle); g_faldStatusHandle = nullptr; return nullptr; }
    g_faldStatusPtr.store(b);
    return b;
}

void ResetDwmHookFaldStatus() {
    std::lock_guard<std::recursive_mutex> lock(g_dwmInjectMutex);
    DwmHookFaldStatus* b = EnsureDwmHookFaldStatus();
    if (!b) return;
    // no DLL writes now (called with none resident): an odd version is a dead writer's, taken over
    const LONG v = (LONG)b->version;
    InterlockedExchange((volatile LONG*)&b->version, v | 1);
    b->magic = 0; b->dwmPid = 0;
    memset(b->_retiredFadeEntry, 0, sizeof(b->_retiredFadeEntry));
    for (DwmHookFaldCoreStatusEntry& e : b->core) e = DwmHookFaldCoreStatusEntry{};
    InterlockedExchange((volatile LONG*)&b->version, (v | 1) + 1);
}

bool ReadDwmHookFaldStatus(DwmHookFaldStatus& out) {
    DwmHookFaldStatus* b = g_faldStatusPtr.load();
    if (!b) return false;
    for (int attempt = 0; attempt < 8; attempt++) {
        const uint32_t v1 = b->version;
        if (v1 & 1u) { YieldProcessor(); continue; }
        std::atomic_thread_fence(std::memory_order_acquire);
        std::memcpy(&out, (const void*)b, sizeof(out));
        std::atomic_thread_fence(std::memory_order_acquire);
        if (b->version == v1) return out.magic == DWM_HOOK_FALD_STATUS_MAGIC;
    }
    return false;
}

bool CreateDwmHookSharedMemory()
{
    std::lock_guard<std::recursive_mutex> lock(g_dwmInjectMutex);
    EnsureDwmHookFaldStatus();   // the DLL opens it from its present path (not fatal without it: no status shown)
    const bool freshMain = !g_sharedMemPtr;

    if (freshMain) {
        // dwm.exe runs as Window Manager\DWM-<n>: the Window Manager group maps it READ only; SYSTEM and Administrators
        // (this process) full; nobody else anything (shared/dwm_hook_security.h). It was a NULL DACL up to 3.0.0: any local
        // process could rewrite the hook's configuration.
        // Head + tuning tail (dwm_hook_config.h, DwmHookSharedConfigEx). An older DLL maps only the
        // 464-byte head of this and is unaffected by the tail.
        bool preexisting = false;
        g_sharedMemHandle = CreateHookObject(DwmHookObjectKind::SectionHostWritesDllReads, L"Shared config",
            [](SECURITY_ATTRIBUTES* sa) {
                return CreateFileMappingW(INVALID_HANDLE_VALUE, sa, PAGE_READWRITE, 0, sizeof(DwmHookSharedConfigEx),
                                          DWM_HOOK_CONFIG_NAME);
            }, &preexisting);

        if (!g_sharedMemHandle) {
            std::wcerr << L"[DWM Hook] Failed to create shared memory: " << GetLastError() << std::endl;
            return false;
        }

        // A mapping of this name that already existed (an older DLL still resident in dwm.exe keeps its
        // handle open) keeps ITS size — the 464-byte head. Then the full view fails: fall back to the
        // head and write no tail (that DLL could not read one anyway).
        g_sharedMemBytes = sizeof(DwmHookSharedConfigEx);
        g_sharedMemPtr = static_cast<DwmHookSharedConfig*>(
            MapViewOfFile(g_sharedMemHandle, FILE_MAP_WRITE, 0, 0, g_sharedMemBytes));
        if (!g_sharedMemPtr && preexisting) {
            g_sharedMemBytes = sizeof(DwmHookSharedConfig);
            g_sharedMemPtr = static_cast<DwmHookSharedConfig*>(
                MapViewOfFile(g_sharedMemHandle, FILE_MAP_WRITE, 0, 0, g_sharedMemBytes));
            if (g_sharedMemPtr)
                std::wcout << L"[DWM Hook] Shared memory pre-existed at the old size: FALD tuning tail not written" << std::endl;
        }

        if (!g_sharedMemPtr) {
            std::wcerr << L"[DWM Hook] Failed to map shared memory: " << GetLastError() << std::endl;
            CloseHandle(g_sharedMemHandle);
            g_sharedMemHandle = nullptr;
            return false;
        }

        // No memset: a new mapping is zero-filled by the OS, and a PRE-EXISTING one is being read by a
        // resident DLL — zeroing it outside the seqlock (version back to 0, an "even = complete" value)
        // let that DLL accept a half-zeroed config. Continue the existing version sequence instead,
        // rounded up to even (an odd value is a write a previous host never finished), and publish the
        // first config through the normal odd/even write, which covers every byte after the version.
        g_sharedMemVersion = 0;
        if (preexisting) {
            const uint32_t existing = reinterpret_cast<volatile const DwmHookSharedConfig*>(g_sharedMemPtr)->version;
            g_sharedMemVersion = (existing + 1u) & ~1u;
        }
    }
    // The live edit preview block. Not fatal: without it an edit in hook mode does not start (no acknowledgement).
    if (!g_mhcPreviewPtr) {
        bool previewPreexisting = false;
        g_mhcPreviewHandle = CreateHookObject(DwmHookObjectKind::SectionShared, L"Live edit preview block",
            [](SECURITY_ATTRIBUTES* sa) {
                return CreateFileMappingW(INVALID_HANDLE_VALUE, sa, PAGE_READWRITE, 0, sizeof(DwmHookMhcPreview),
                                          DWM_HOOK_MHC_PREVIEW_NAME);
            }, &previewPreexisting);
        if (g_mhcPreviewHandle) {
            g_mhcPreviewPtr = static_cast<DwmHookMhcPreview*>(
                MapViewOfFile(g_mhcPreviewHandle, FILE_MAP_WRITE, 0, 0, sizeof(DwmHookMhcPreview)));
            if (!g_mhcPreviewPtr) {
                CloseHandle(g_mhcPreviewHandle);
                g_mhcPreviewHandle = nullptr;
            } else if (previewPreexisting) {
                // A resident DLL may still hold this block: continue its sequences, so neither an old version nor an
                // old acknowledgement passes for a new one.
                g_mhcPreviewVersion = (g_mhcPreviewPtr->version + 1u) & ~1u;
                g_mhcPreviewGenCounter = (std::max)(g_mhcPreviewPtr->gen, (uint32_t)g_mhcPreviewPtr->ackGen);
            }
        }
        if (!g_mhcPreviewPtr)
            std::wcerr << L"[DWM Hook] Live edit preview block unavailable: " << GetLastError() << std::endl;
    }
    // A live edit still running (the hook was re-injected under it): put its block back before the first push.
    if (g_mhcPreviewWanted && WriteWantedMhcPreviewBlock() != 0)
        std::wcout << L"[DWM Hook] Live edit preview re-published to the new shared memory" << std::endl;

    // The standing MHC stages' block. Not fatal: without it no stage is ever acknowledged (mhc_fallback.h says so).
    if (!g_mhcStandPtr) {
        bool standPreexisting = false;
        g_mhcStandHandle = CreateHookObject(DwmHookObjectKind::SectionShared, L"Standing MHC stage block",
            [](SECURITY_ATTRIBUTES* sa) {
                return CreateFileMappingW(INVALID_HANDLE_VALUE, sa, PAGE_READWRITE, 0, sizeof(DwmHookMhcStanding),
                                          DWM_HOOK_MHC_STANDING_NAME);
            }, &standPreexisting);
        if (g_mhcStandHandle) {
            g_mhcStandPtr = static_cast<DwmHookMhcStanding*>(
                MapViewOfFile(g_mhcStandHandle, FILE_MAP_WRITE, 0, 0, sizeof(DwmHookMhcStanding)));
            if (!g_mhcStandPtr) {
                CloseHandle(g_mhcStandHandle);
                g_mhcStandHandle = nullptr;
            } else if (standPreexisting) {
                // A resident DLL may still hold this block: continue its sequences (version, generation, and the
                // entries' content generations, which its acknowledgements name).
                g_mhcStandVersion = (g_mhcStandPtr->version + 1u) & ~1u;
                g_mhcStandGenCounter = (std::max)(g_mhcStandGenCounter, (uint32_t)g_mhcStandPtr->gen);
                for (int i = 0; i < MAX_DWM_HOOK_MONITORS; i++)
                    g_mhcStandContentCounter = (std::max)({ g_mhcStandContentCounter,
                                                            (uint32_t)g_mhcStandPtr->entry[i].contentGen,
                                                            (uint32_t)g_mhcStandPtr->ackGen[i] });
            }
        }
        if (!g_mhcStandPtr)
            std::wcerr << L"[DWM Hook] Standing MHC stage block unavailable: " << GetLastError() << std::endl;
    }
    // A new or re-opened shared-memory session (including watchdog re-injection after a DWM restart, where the
    // mappings outlived the dead dwm.exe): re-resolve every wanted monitor's current desktop position and bump its
    // contentGen so WriteWantedMhcStandingBlock writes it and DwmHookMhcStandingShown cannot match a stale ackGen
    // before the new DLL actually draws the stage.
    if (g_mhcStandPtr) {
        std::lock_guard<std::mutex> settingsLock(g_monitorSettingsMutex);
        for (MhcStandWanted& w : g_mhcStandWanted) {
            if (!w.used) continue;
            // The index may name another display by now (a re-enumeration the fallback pass has not seen yet): follow
            // the display, and drop a stage whose display is gone (the next pass publishes what is right).
            const int idx = ResolveMhcStandMonitor(w.stage);
            MONITORINFO info = { sizeof(info) };
            if (idx < 0 || !GetMonitorInfo(g_gui.monitors[(size_t)idx], &info)) {
                w = MhcStandWanted{};
                continue;
            }
            w.stage.monitorIndex = idx;
            w.left = info.rcMonitor.left;
            w.top = info.rcMonitor.top;
            if (++g_mhcStandContentCounter == 0) ++g_mhcStandContentCounter;
            w.contentGen = g_mhcStandContentCounter;
        }
    }
    if (WriteWantedMhcStandingBlock() != 0)
        std::wcout << L"[DWM Hook] Standing MHC stage(s) re-published to the new shared memory" << std::endl;

    if (freshMain) {
        UpdateDwmHookSharedConfig();
        StartFaldSettleKicker();
        std::wcout << L"[DWM Hook] Shared memory created OK" << std::endl;
    }
    return true;
}

static std::atomic<uint32_t> g_hookFaldDumpReq{ 0 };
static std::atomic<bool> g_hookFaldDumpInFlight{ false };

bool RequestDwmHookFaldDump(int monIdx, bool isHDR, const std::wstring& destDir,
                            std::shared_ptr<void> clientToken, std::string& error)
{
    if (!IsDwmHookActive()) { error = "DWM hook is not active"; return false; }
    if (!clientToken) { error = "client impersonation token unavailable"; return false; }

    int targetLeft = 0, targetTop = 0;
    {
        std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
        if (monIdx < 0 || monIdx >= (int)g_gui.monitors.size() || monIdx >= (int)g_gui.monitorSettings.size()) {
            error = "monitor index out of range";
            return false;
        }
        const FaldSettings& fs = isHDR ? g_gui.monitorSettings[monIdx].hdrColorCorrection.fald
                                       : g_gui.monitorSettings[monIdx].sdrColorCorrection.fald;
        if (!fs.enabled || fs.paramsPath.empty()) {
            error = "FALD layer is not enabled on this monitor/mode";
            return false;
        }
        MONITORINFO info = { sizeof(info) };
        if (!GetMonitorInfoW(g_gui.monitors[monIdx], &info)) {
            error = "could not read monitor position";
            return false;
        }
        targetLeft = info.rcMonitor.left;
        targetTop = info.rcMonitor.top;
    }

    uint32_t dxgiIdx = MAX_DWM_HOOK_MONITORS;
    {
        std::lock_guard<std::recursive_mutex> lock(g_dwmInjectMutex);
        const auto& mons = EnumerateDxgiMonitors();
        for (uint32_t i = 0; i < mons.size() && i < MAX_DWM_HOOK_MONITORS; i++) {
            if (mons[i].left == targetLeft && mons[i].top == targetTop) {
                if (mons[i].hdr != isHDR) {
                    error = std::string("monitor is in ") + (mons[i].hdr ? "HDR" : "SDR") + ", not " + (isHDR ? "HDR" : "SDR");
                    return false;
                }
                dxgiIdx = i;
                break;
            }
        }
    }
    if (dxgiIdx >= MAX_DWM_HOOK_MONITORS) { error = "monitor not found in DWM hook topology"; return false; }

    bool expected = false;
    if (!g_hookFaldDumpInFlight.compare_exchange_strong(expected, true)) {
        error = "a hook FALD dump is already in progress";
        return false;
    }

    // Clear stale dump files in %ProgramData%\DesktopLUT\hook\fald_dump\ before arming.
    const HookFolderLayout layout = HookFolderLayoutUnder(ProgramDataFolder());
    if (layout.hook.empty()) {
        g_hookFaldDumpInFlight.store(false);
        error = "hook folder unavailable";
        return false;
    }
    HookDir hookWriteDir;
    if (OpenPlainDirectory(layout.hook, hookWriteDir) == 0) {
        DeleteChildAt(hookWriteDir.get(), L"fald_dump");
    }
    const std::wstring hookDumpDir = layout.InHook(L"fald_dump");

    // Publish authenticated dump request over shared config and wake recomposition.
    const uint32_t prevGen = g_hookFaldDumpReq.load(std::memory_order_relaxed) >> 8;
    const uint32_t nextGen = ((prevGen + 1u) & 0xFFFFFFu) ? ((prevGen + 1u) & 0xFFFFFFu) : 1u;
    g_hookFaldDumpReq.store((nextGen << 8) | (dxgiIdx & 0xFu), std::memory_order_release);
    UpdateDwmHookSharedConfig();
    if (g_gui.hwndMain) PostMessageW(g_gui.hwndMain, WM_FALD_RECOMPOSE, 0, 0);

    // Copy dumped files from hook\fald_dump\ into destDir under the pipe client's token (never elevated write!).
    std::wstring dst = destDir;
    if (!dst.empty() && dst.back() != L'\\' && dst.back() != L'/') dst += L'\\';
    const std::wstring writeRoot = layout.hook;
    std::thread([hookDumpDir, dst, tok = std::move(clientToken), writeRoot]() {
        struct ReleaseGuard { ~ReleaseGuard() { g_hookFaldDumpInFlight.store(false); } } releaseGuard;
        const std::wstring sentinel = hookDumpDir + L"\\fald_dump.txt";
        const ULONGLONG deadline = GetTickCount64() + 5000;
        bool ready = false;
        while (GetTickCount64() < deadline) {
            if (GetFileAttributesW(sentinel.c_str()) != INVALID_FILE_ATTRIBUTES) {
                // hook_fald.cpp writes fald_dump.txt strictly after closing fald_out.rgba16f.
                ready = true;
                break;
            }
            Sleep(25);
        }
        if (ready) {
            WIN32_FIND_DATAW fd{};
            HANDLE hFind = FindFirstFileW((hookDumpDir + L"\\*").c_str(), &fd);
            if (hFind != INVALID_HANDLE_VALUE) {
                do {
                    if (fd.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) continue;
                    std::vector<char> bytes;
                    if (!ReadWholeFile(hookDumpDir + L"\\" + fd.cFileName, bytes, nullptr, 128ull * 1024 * 1024)) continue;
                    if (SetThreadToken(nullptr, tok.get())) {
                        HANDLE out = CreateFileW((dst + fd.cFileName).c_str(), GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS,
                                                 FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
                        if (out != INVALID_HANDLE_VALUE) {
                            BY_HANDLE_FILE_INFORMATION fi{};
                            if (GetFileInformationByHandle(out, &fi) &&
                                !(fi.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY))) {
                                SetFilePointer(out, 0, nullptr, FILE_BEGIN);
                                SetEndOfFile(out);
                                DWORD wrote = 0;
                                WriteFile(out, bytes.data(), (DWORD)bytes.size(), &wrote, nullptr);
                            }
                            CloseHandle(out);
                        }
                        RevertToSelf();
                    }
                } while (FindNextFileW(hFind, &fd));
                FindClose(hFind);
            }
        }
        HookDir hd;
        if (OpenPlainDirectory(writeRoot, hd) == 0) DeleteChildAt(hd.get(), L"fald_dump");
    }).detach();
    return true;
}

// The FALD conv pass's variant for the hook (DwmHookFaldPackConvHint, bits 20-23 of faldFlags): the overlay's auto-tune
// record (src/fald.cpp, FaldConvTuneCacheFile) for the adapter of the monitor and the lattice of the panel file the hook
// holds. The variants are byte-identical (shared/fald_conv_tune.h): the hint only spares the hook its own timing, it can
// never change a pixel. The hook itself reads no file (dwm.exe); the host reads them here only when their stamps moved:
// a memo per (position, mode) keyed on the held panel file's stamp + content hash and the cache file's (path, size,
// mtime). The cache file is re-stamped only when this process stored a record (FaldConvTuneCacheGeneration), the panel
// changed, or a while passed (another writer); every other call is a few compares. Under g_dwmInjectMutex.
struct HookConvHintMemo {
    int left = 0, top = 0;
    bool hdr = false;
    std::wstring panelPath;                     // the held panel file the lattice below was read from
    unsigned long long panelSize = 0, panelMtime = 0;
    uint64_t panelHash = 0;
    bool panelHashValid = false;
    bool latticeOk = false;                     // the file parsed (and is the bytes the hook holds)
    unsigned int cols = 0, rows = 0, sub = 0, wt = 0, ht = 0, we = 0, he = 0;
    std::string adapterKey;                     // FaldConvTuneDeviceKey's text for the monitor's adapter ("" = not found)
    std::string cachePath;
    unsigned long long cacheSize = 0, cacheMtime = 0;
    bool cacheStampOk = false;
    uint32_t storeGen = 0;
    unsigned long long checkedMs = 0;           // GetTickCount64 of the last stamp check
    bool everChecked = false;
    uint32_t hint = 0;                          // 0 = none, else variant + 1
};
static std::vector<HookConvHintMemo> g_hookConvHints;
static const unsigned long long HOOK_CONV_HINT_RECHECK_MS = 60000ull;   // an outside edit of the cache file is seen by then

// FaldConvTuneDeviceKey (shared/fald_conv_tune.cpp) for the adapter that drives the output at (left, top): the same text
// the overlay's device produced on that adapter (description | vendor:device | UMD version).
static std::string HookConvAdapterKeyAt(int left, int top)
{
    std::string key;
    IDXGIFactory1* factory = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))) || !factory) return key;
    IDXGIAdapter1* adapter = nullptr;
    for (UINT ai = 0; key.empty() && factory->EnumAdapters1(ai, &adapter) == S_OK; ai++) {
        IDXGIOutput* output = nullptr;
        bool match = false;
        for (UINT oi = 0; !match && adapter->EnumOutputs(oi, &output) == S_OK; oi++) {
            DXGI_OUTPUT_DESC od = {};
            if (SUCCEEDED(output->GetDesc(&od)) && od.DesktopCoordinates.left == left && od.DesktopCoordinates.top == top)
                match = true;
            output->Release();
        }
        if (match) key = FaldAdapterKeyFromAdapter(adapter);
        adapter->Release();
    }
    factory->Release();
    return key;
}

static bool HookConvCacheStamp(const std::string& pathUtf8, unsigned long long& size, unsigned long long& mtime)
{
    size = 0; mtime = 0;
    if (pathUtf8.empty()) return false;
    const int n = MultiByteToWideChar(CP_UTF8, 0, pathUtf8.c_str(), -1, nullptr, 0);
    if (n <= 1) return false;
    std::wstring w(static_cast<size_t>(n) - 1, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, pathUtf8.c_str(), -1, &w[0], n);
    WIN32_FILE_ATTRIBUTE_DATA a = {};
    if (!GetFileAttributesExW(w.c_str(), GetFileExInfoStandard, &a)) return false;
    size = (static_cast<unsigned long long>(a.nFileSizeHigh) << 32) | a.nFileSizeLow;
    mtime = (static_cast<unsigned long long>(a.ftLastWriteTime.dwHighDateTime) << 32) | a.ftLastWriteTime.dwLowDateTime;
    return true;
}

// The hint for the hook's entry (left, top, hdr): 0 when the hook holds no panel file there or no record knows the key.
static uint32_t HookConvHintFor(int left, int top, bool hdr)
{
    const HookFaldPanel* held = FindHookFaldPanel(left, top, hdr);
    if (!held || held->wantPath.empty()) return 0;
    HookConvHintMemo* m = nullptr;
    for (HookConvHintMemo& e : g_hookConvHints)
        if (e.left == left && e.top == top && e.hdr == hdr) { m = &e; break; }
    if (!m) {
        if (g_hookConvHints.size() >= 2 * MAX_DWM_HOOK_MONITORS) g_hookConvHints.erase(g_hookConvHints.begin());
        HookConvHintMemo e;
        e.left = left; e.top = top; e.hdr = hdr;
        g_hookConvHints.push_back(e);
        m = &g_hookConvHints.back();
    }
    const bool panelSame = m->everChecked && m->panelPath == held->wantPath && m->panelSize == held->wantSize &&
                           m->panelMtime == held->wantMtime && m->panelHashValid == held->wantHashValid &&
                           m->panelHash == held->wantHash;
    const uint32_t gen = FaldConvTuneCacheGeneration();
    const unsigned long long now = GetTickCount64();
    if (panelSame && m->storeGen == gen && now - m->checkedMs < HOOK_CONV_HINT_RECHECK_MS) return m->hint;
    const bool firstCheck = !m->everChecked;
    m->everChecked = true;
    m->checkedMs = now;
    m->storeGen = gen;
    bool relook = !panelSame;
    if (!panelSame) {
        m->panelPath = held->wantPath;
        m->panelSize = held->wantSize; m->panelMtime = held->wantMtime;
        m->panelHash = held->wantHash; m->panelHashValid = held->wantHashValid;
        m->latticeOk = false;
        std::vector<char> bytes;
        DWORD readErr = 0;
        FaldPanelParams p;
        std::string err;
        // Only the bytes the hook holds (the hash of what was staged or sent): a newer file waits for its delivery.
        if (ReadWholeFile(held->wantPath, bytes, &readErr) &&
            (!held->wantHashValid || FaldPanelContentHash(bytes.data(), bytes.size()) == held->wantHash) &&
            ParseFaldPanelParams(bytes.data(), bytes.size(), p, err)) {
            m->cols = p.cols; m->rows = p.rows; m->sub = p.sub;
            m->wt = 2 * p.reachTrueC + 1; m->ht = 2 * p.reachTrueR + 1;
            m->we = 2 * p.reachEstC + 1; m->he = 2 * p.reachEstR + 1;
            m->latticeOk = true;
        }
    }
    if (!panelSame || firstCheck || m->adapterKey.empty()) {
        const std::string a = HookConvAdapterKeyAt(left, top);
        if (a != m->adapterKey) { m->adapterKey = a; relook = true; }
    }
    const std::string path = FaldConvTuneCacheFile();
    unsigned long long cs = 0, cm = 0;
    const bool stampOk = HookConvCacheStamp(path, cs, cm);
    if (path != m->cachePath || stampOk != m->cacheStampOk || cs != m->cacheSize || cm != m->cacheMtime) relook = true;
    m->cachePath = path; m->cacheStampOk = stampOk; m->cacheSize = cs; m->cacheMtime = cm;
    if (!relook) return m->hint;
    uint32_t hint = 0;
    if (m->latticeOk && stampOk && !m->adapterKey.empty()) {
        FaldConvTuneRecord rec;
        const std::string key = FaldConvTuneKey(m->adapterKey, m->cols, m->rows, m->sub, m->wt, m->ht, m->we, m->he);
        if (FaldConvTuneCacheLookup(path, key, rec) && rec.variant < FALD_CONV_TUNE_VARIANTS) hint = rec.variant + 1u;
    }
    if (hint != m->hint)
        std::wcout << L"[DWM Hook] FALD conv hint pos(" << left << L"," << top << L") " << (hdr ? L"HDR" : L"SDR") << L": "
                   << (hint ? (L"variant " + std::to_wstring(hint - 1u) + L" (the overlay's measurement)") : std::wstring(L"none"))
                   << std::endl;
    m->hint = hint;
    return hint;
}

void UpdateDwmHookSharedConfig()
{
    std::lock_guard<std::recursive_mutex> lock(g_dwmInjectMutex);
    if (!g_sharedMemPtr) return;

    DwmHookSharedConfigEx ex = {};
    DwmHookSharedConfig& cfg = ex.head;
    ex.tail.magic = DWM_HOOK_TAIL_MAGIC;
    ex.tail.layoutVersion = DWM_HOOK_TAIL_LAYOUT_VERSION;
    ex.tail.tuningBytes = sizeof(DwmHookFaldTuning);
    cfg.hostPid = GetCurrentProcessId();
    cfg.lutReloadFlag = g_sharedMemPtr->lutReloadFlag;
    const bool beacon = g_hookBeaconActive.load();
    cfg.beaconActive = beacon ? 1u : 0u;
    cfg.beaconGeneration = g_hookBeaconGeneration.load();
    cfg.beaconSize = DWM_HOOK_BEACON_SIZE;
    cfg.hdrDitherOff = g_hdrDither.load() ? 0u : 1u;
    cfg.mhcPreviewGen = g_mhcPreviewPtr ? g_mhcPreviewPublished.load() : 0u;
    cfg.mhcStandingGen = g_mhcStandPtr ? g_mhcStandPublished.load() : 0u;
    cfg.faldDumpRequest = g_hookFaldDumpReq.load(std::memory_order_acquire);

    // Use cached DXGI monitor info (refreshed on inject and WM_DISPLAYCHANGE)
    const auto& mons = EnumerateDxgiMonitors();

    cfg.numMonitors = static_cast<uint32_t>(std::min(mons.size(), static_cast<size_t>(MAX_DWM_HOOK_MONITORS)));

    // The conv hints first, outside g_monitorSettingsMutex (a stamp moved = a file read; else a few compares).
    uint32_t convHints[MAX_DWM_HOOK_MONITORS] = {};
    for (uint32_t i = 0; i < cfg.numMonitors; i++) convHints[i] = HookConvHintFor(mons[i].left, mons[i].top, mons[i].hdr);

    {
        std::lock_guard<std::mutex> settingsLock(g_monitorSettingsMutex);
        for (uint32_t i = 0; i < cfg.numMonitors; i++) {
            auto& mc = cfg.monitors[i];
            mc.left = mons[i].left;
            mc.top = mons[i].top;
            mc.width = static_cast<uint32_t>(mons[i].w);
            mc.height = static_cast<uint32_t>(mons[i].h);
            mc.bpc = static_cast<uint32_t>(mons[i].bpc);
            mc.isHdr = mons[i].hdr ? 1 : 0;

            // Match to GUI monitor settings by position
            for (size_t mi = 0; mi < g_gui.monitors.size() && mi < g_gui.monitorSettings.size(); mi++) {
                MONITORINFO info = { sizeof(info) };
                if (GetMonitorInfo(g_gui.monitors[mi], &info)) {
                    if (info.rcMonitor.left == mc.left && info.rcMonitor.top == static_cast<int32_t>(mc.top)) {
                        const auto& tm = g_gui.monitorSettings[mi].hdrColorCorrection.tonemap;
                        // A live edit on this display holds tone mapping and FALD off (mhc_preview.h).
                        const bool held = MhcPreviewHolds(static_cast<int>(mi), mc.isHdr != 0);
                        mc.tonemapEnabled = (tm.enabled && !held) ? 1 : 0;
                        mc.tonemapCurve = ConvertTonemapCurve(static_cast<int>(tm.curve));
                        mc.sourcePeakNits = tm.sourcePeakNits;
                        mc.targetPeakNits = tm.targetPeakNits;
                        mc.dynamicPeak = tm.dynamicPeak ? 1 : 0;
                        mc.beaconColorId = beacon ? DwmHookBeaconColorIdForMonitor(static_cast<uint32_t>(mi)) : 0;
                        // 3D LUT bypass of the mode the monitor is in now (the cube itself stays staged).
                        if (mc.isHdr ? g_gui.monitorSettings[mi].hdrLutBypass : g_gui.monitorSettings[mi].sdrLutBypass)
                            cfg.lutOffMask |= 1u << i;
                        // FALD: the settings of the mode the monitor is in RIGHT NOW — the hook holds
                        // one correction per monitor and picked its panel file by that mode at attach.
                        // A configured-but-pathless layer is off (the DLL has no file to read either).
                        const auto& fs = mc.isHdr ? g_gui.monitorSettings[mi].hdrColorCorrection.fald
                                                  : g_gui.monitorSettings[mi].sdrColorCorrection.fald;
                        cfg.faldFlags[i] = DwmHookFaldPackCore2(
                                           DwmHookFaldPack(fs.enabled && !fs.paramsPath.empty() && !held,
                                                           static_cast<uint32_t>(fs.debugMode),
                                                           static_cast<int>(fs.pedMode),
                                                           fs.star.enabled ? 1 : 0,
                                                           g_faldCoreForce.load() ? 1 : 0),   // bit 11: the core's rate cap forced off
                                           fs.coreMode);                                      // bits 16-19: the core's mode (KC5)
                        cfg.faldFlags[i] = DwmHookFaldPackConvHint(cfg.faldFlags[i], convHints[i]);   // bits 20-23
                        FaldStarfieldSettings st = fs.star;
                        FaldStarfieldClamp(st);
                        DwmHookFaldTuning& t = ex.tail.fald[i];
                        t.starEven = st.even; t.starTargetGain = st.targetGain;   // _retiredStarLift stays 0 (ex = {})
                        t.starTargetSigma = st.targetSigma; t.starKeepNits = st.keepNits; t.starCapNits = st.capNits;
                        t.starStrength = st.strength; t.starAreaLo = st.areaLo; t.starAreaHi = st.areaHi;
                        t.starPeakHi = st.peakHi; t.starNbLo = st.nbLo; t.starNbHi = st.nbHi;
                        t.starReach = st.reach; t.starEvenReach = st.evenReach;
                        // LED lag (the panel clock): clamped here, re-bounded by the DLL (the retired words stay 0)
                        t.tempMode = FaldTemporalModeOf(fs.temporalMode);
                        t.tempClockClosure = FaldPanelClockClosure(fs.clockClosure);
                        t.tempClockParity = FaldPanelClockParity(fs.clockParity);
                        t.refreshMs = mons[i].refreshMs;
                        // A debug view: DesktopLUT's own windows on this monitor keep the corrected picture
                        // (shared/fald_exempt.h). Only while the view is on; else the words stay 0.
                        if (fs.debugMode != 0) {
                            const std::vector<FaldExemptRect> desk = FaldExemptRects();
                            FaldExemptRect mr[FALD_EXEMPT_WIRE_RECTS];
                            const int n = FaldExemptForMonitor(desk.data(), static_cast<int>(desk.size()), mc.left, mc.top,
                                                               static_cast<int>(mc.width), static_cast<int>(mc.height),
                                                               mons[i].rotation == DXGI_MODE_ROTATION_ROTATE180, mr,
                                                               FALD_EXEMPT_WIRE_RECTS);
                            FaldExemptPack(mr, n, t.exempt);
                        }
                        break;
                    }
                }
            }
        }
    }

    // FALD panel files delivered live: the generation each monitor's layer is to hold, per mode (0 = the staged file).
    // From the hook's own table, not from the settings: a generation is only ever published for a complete section.
    for (uint32_t i = 0; i < cfg.numMonitors; i++)
        for (const HookFaldPanel& e : g_hookFaldPanels)
            if (e.left == cfg.monitors[i].left && e.top == cfg.monitors[i].top)
                ex.tail.fald[i].panelGen[e.hdr ? 1 : 0] = FaldPanelTrackPublishedGen(e.track);

    // The FALD service thread is parked while no monitor has the layer on: bring it up (its per-monitor events) before
    // the DLL can read a config that switches the layer on.
    SetFaldKickerWanted(DwmHookConfigWantsFaldKicker(cfg));

    // Seqlock write: odd version = write in progress, even = complete.
    // Reader rejects odd versions and mismatched pre/post-copy versions.
    *reinterpret_cast<volatile uint32_t*>(&g_sharedMemPtr->version) = ++g_sharedMemVersion;  // odd = write in progress
    std::atomic_thread_fence(std::memory_order_acq_rel);
    cfg.version = 0;
    memcpy(reinterpret_cast<char*>(g_sharedMemPtr) + sizeof(uint32_t),
           reinterpret_cast<const char*>(&ex) + sizeof(uint32_t),
           g_sharedMemBytes - sizeof(uint32_t));   // head + tail (when mapped) inside one seqlock write
    std::atomic_thread_fence(std::memory_order_acq_rel);
    *reinterpret_cast<volatile uint32_t*>(&g_sharedMemPtr->version) = ++g_sharedMemVersion;  // even = write complete

    // What the hook renders changed (tonemap on/off, curve, peaks, dither, FALD switches/tuning, an HDR flip):
    // make DWM re-compose the whole screen now. On a static desktop DWM composes nothing, so a change only
    // showed at the next desktop change and an A/B toggle looked dead. Identical re-sends (the post-modeset
    // resends, the settle kicker's refreshes) change nothing and request nothing; beacon / host fields are not
    // rendering. The first push after an injection is covered by WM_DWMHOOK_INJECTED.
    {
        DwmHookSharedConfigEx render = ex;   // zero-initialised: padding is deterministic
        render.head.hostPid = 0;
        render.head.lutReloadFlag = 0;
        render.head.beaconActive = 0;
        render.head.beaconGeneration = 0;
        for (uint32_t i = 0; i < MAX_DWM_HOOK_MONITORS; i++) render.head.monitors[i].beaconColorId = 0;
        uint64_t h = 1469598103934665603ull;   // FNV-1a
        const unsigned char* p = reinterpret_cast<const unsigned char*>(&render);
        for (size_t i = 0; i < sizeof(render); i++) { h ^= p[i]; h *= 1099511628211ull; }
        static uint64_t s_lastRenderHash = 0;
        if (s_lastRenderHash != 0 && h != s_lastRenderHash) RequestFaldFullRecompose();
        s_lastRenderHash = h;
    }
}

void CloseDwmHookSharedMemory()
{
    std::lock_guard<std::recursive_mutex> lock(g_dwmInjectMutex);
    StopFaldSettleKicker();   // (its thread never takes g_dwmInjectMutex)
    ResetHookFaldPanels();    // the live deliveries' sections (the DLL that read them is gone or going)
    if (g_sharedMemPtr) {
        UnmapViewOfFile(g_sharedMemPtr);
        g_sharedMemPtr = nullptr;
    }
    if (g_sharedMemHandle) {
        CloseHandle(g_sharedMemHandle);
        g_sharedMemHandle = nullptr;
    }
    g_sharedMemVersion = 0;
    if (g_mhcPreviewPtr) { UnmapViewOfFile(g_mhcPreviewPtr); g_mhcPreviewPtr = nullptr; }
    if (g_mhcPreviewHandle) { CloseHandle(g_mhcPreviewHandle); g_mhcPreviewHandle = nullptr; }
    g_mhcPreviewVersion = 0;
    g_mhcPreviewPublished = 0;
    if (g_mhcStandPtr) { UnmapViewOfFile(g_mhcStandPtr); g_mhcStandPtr = nullptr; }
    if (g_mhcStandHandle) { CloseHandle(g_mhcStandHandle); g_mhcStandHandle = nullptr; }
    g_mhcStandVersion = 0;
    g_mhcStandPublished = 0;   // the wanted set stays: a new mapping publishes it again
}

// Writes the wanted block into the mapping under its seqlock with a new generation (g_dwmInjectMutex held). The
// monitor's desktop position is resolved now: a re-publish after a display change keys the block to where it is.
static uint32_t WriteWantedMhcPreviewBlock() {
    if (!g_mhcPreviewPtr || !g_mhcPreviewWanted) return 0;
    DwmHookMhcPreview& w = g_mhcPreviewWantedBlock;
    {
        std::lock_guard<std::mutex> settingsLock(g_monitorSettingsMutex);
        if (g_mhcPreviewWantedMonitor >= 0 && g_mhcPreviewWantedMonitor < (int)g_gui.monitors.size()) {
            MONITORINFO info = { sizeof(info) };
            if (GetMonitorInfo(g_gui.monitors[g_mhcPreviewWantedMonitor], &info)) {
                w.left = info.rcMonitor.left;
                w.top = info.rcMonitor.top;
            }
        }
    }
    uint32_t gen = ++g_mhcPreviewGenCounter;
    if (gen == 0) gen = ++g_mhcPreviewGenCounter;   // 0 means "no preview"
    DwmHookMhcPreview* b = g_mhcPreviewPtr;
    *reinterpret_cast<volatile uint32_t*>(&b->version) = ++g_mhcPreviewVersion;   // odd = write in progress
    std::atomic_thread_fence(std::memory_order_acq_rel);
    b->magic = DWM_HOOK_MHC_PREVIEW_MAGIC;
    b->gen = gen;
    b->left = w.left;
    b->top = w.top;
    b->isHdr = w.isHdr;
    b->lutSize = w.lutSize;
    memcpy(b->matrix, w.matrix, sizeof(b->matrix));
    for (int ch = 0; ch < 3; ch++) memcpy(b->lut[ch], w.lut[ch], (size_t)w.lutSize * sizeof(float));
    std::atomic_thread_fence(std::memory_order_acq_rel);
    *reinterpret_cast<volatile uint32_t*>(&b->version) = ++g_mhcPreviewVersion;   // even = complete
    g_mhcPreviewPublished = gen;
    return gen;
}

uint32_t PublishDwmHookMhcPreview(int monitorIndex, bool isHdr, const float applied[9], int lutSize,
                                  const std::vector<float> lut[3])
{
    {
        std::lock_guard<std::recursive_mutex> lock(g_dwmInjectMutex);
        if (lutSize < 2 || lutSize > DWM_HOOK_MHC_PREVIEW_LUT_MAX) return 0;
        for (int ch = 0; ch < 3; ch++)
            if ((int)lut[ch].size() < lutSize) return 0;
        {
            std::lock_guard<std::mutex> settingsLock(g_monitorSettingsMutex);
            if (monitorIndex < 0 || monitorIndex >= (int)g_gui.monitors.size()) return 0;
        }
        // The wanted block is kept current even while the mapping is down (the hook stopped): a re-created mapping
        // re-publishes the latest curve, never an older one.
        DwmHookMhcPreview& w = g_mhcPreviewWantedBlock;
        w.isHdr = isHdr ? 1u : 0u;
        w.lutSize = (uint32_t)lutSize;
        memcpy(w.matrix, applied, sizeof(w.matrix));
        for (int ch = 0; ch < 3; ch++) memcpy(w.lut[ch], lut[ch].data(), (size_t)lutSize * sizeof(float));
        g_mhcPreviewWanted = true;
        g_mhcPreviewWantedMonitor = monitorIndex;
        if (!g_mhcPreviewPtr || !g_sharedMemPtr) return 0;
        if (WriteWantedMhcPreviewBlock() == 0) return 0;
    }
    // The config carries the generation; its render hash changes, so DWM re-composes the screen (a static desktop
    // shows the change too).
    UpdateDwmHookSharedConfig();
    return g_mhcPreviewPublished.load();
}

bool ClearDwmHookMhcPreview()
{
    {
        std::lock_guard<std::recursive_mutex> lock(g_dwmInjectMutex);
        g_mhcPreviewWanted = false;
        g_mhcPreviewWantedMonitor = -1;
    }
    if (g_mhcPreviewPublished.exchange(0) == 0) return false;
    UpdateDwmHookSharedConfig();
    return true;
}

uint32_t DwmHookMhcPreviewGen() { return g_mhcPreviewPublished.load(); }

uint32_t DwmHookMhcPreviewAck()
{
    std::lock_guard<std::recursive_mutex> lock(g_dwmInjectMutex);
    return g_mhcPreviewPtr ? (uint32_t)g_mhcPreviewPtr->ackGen : 0u;
}

// ---------------------------------------------------------------------------
// Standing MHC stages (dwm_hook_config.h DwmHookMhcStanding)
// ---------------------------------------------------------------------------

// Writes the wanted set into the mapping under its seqlock with a new block generation (g_dwmInjectMutex held).
// Returns the generation, 0 when the mapping is down or nothing is wanted (the config then carries 0 = no stage).
static uint32_t WriteWantedMhcStandingBlock() {
    bool any = false;
    for (const MhcStandWanted& w : g_mhcStandWanted) any = any || w.used;
    if (!g_mhcStandPtr || !any) {
        g_mhcStandPublished = 0;
        return 0;
    }
    uint32_t gen = ++g_mhcStandGenCounter;
    if (gen == 0) gen = ++g_mhcStandGenCounter;   // 0 means "no stage"
    DwmHookMhcStanding* b = g_mhcStandPtr;
    *reinterpret_cast<volatile uint32_t*>(&b->version) = ++g_mhcStandVersion;   // odd = write in progress
    std::atomic_thread_fence(std::memory_order_acq_rel);
    b->magic = DWM_HOOK_MHC_STANDING_MAGIC;
    b->gen = gen;
    for (int i = 0; i < MAX_DWM_HOOK_MONITORS; i++) {
        const MhcStandWanted& w = g_mhcStandWanted[i];
        DwmHookMhcStandingEntry& e = b->entry[i];
        if (!w.used) {
            e.contentGen = 0;
            continue;
        }
        if (e.contentGen == w.contentGen) continue;   // this slot already holds it (the LUTs are 48 KB)
        e.left = w.left;
        e.top = w.top;
        e.isHdr = w.stage.isHdr ? 1u : 0u;
        e.lutSize = (uint32_t)w.stage.lutSize;
        memcpy(e.matrix, w.stage.applied, sizeof(e.matrix));
        for (int ch = 0; ch < 3; ch++)
            memcpy(e.lut[ch], w.stage.lut[ch].data(), (size_t)w.stage.lutSize * sizeof(float));
        e.contentGen = w.contentGen;
    }
    std::atomic_thread_fence(std::memory_order_acq_rel);
    *reinterpret_cast<volatile uint32_t*>(&b->version) = ++g_mhcStandVersion;   // even = complete
    g_mhcStandPublished = gen;
    return gen;
}

bool SetDwmHookMhcStanding(const std::vector<DwmHookMhcStandingStage>& stages)
{
    bool changed = false;
    {
        std::lock_guard<std::recursive_mutex> lock(g_dwmInjectMutex);
        // Where each stage's monitor is now (the block keys an entry by desktop position).
        struct Placed { const DwmHookMhcStandingStage* stage; int left, top; };
        std::vector<Placed> placed;
        {
            std::lock_guard<std::mutex> settingsLock(g_monitorSettingsMutex);
            for (const DwmHookMhcStandingStage& s : stages) {
                if (placed.size() >= MAX_DWM_HOOK_MONITORS) break;
                if (s.monitorIndex < 0 || s.monitorIndex >= (int)g_gui.monitors.size()) continue;
                // The index must still name the display the stage was built for (else it is skipped here and the
                // next fallback pass, which sees the new enumeration, publishes it where it belongs).
                if (ResolveMhcStandMonitor(s) != s.monitorIndex) continue;
                if (s.lutSize < 2 || s.lutSize > DWM_HOOK_MHC_PREVIEW_LUT_MAX) continue;
                if ((int)s.lut[0].size() < s.lutSize || (int)s.lut[1].size() < s.lutSize ||
                    (int)s.lut[2].size() < s.lutSize)
                    continue;
                MONITORINFO info = { sizeof(info) };
                if (!GetMonitorInfo(g_gui.monitors[s.monitorIndex], &info)) continue;
                placed.push_back({ &s, info.rcMonitor.left, info.rcMonitor.top });
            }
        }
        // A display keeps its slot (the DLL keeps one texture per slot); a slot nothing wants any more is freed.
        bool kept[MAX_DWM_HOOK_MONITORS] = {};
        std::vector<int> slotOf(placed.size(), -1);
        for (size_t p = 0; p < placed.size(); p++)
            for (int i = 0; i < MAX_DWM_HOOK_MONITORS; i++)
                if (g_mhcStandWanted[i].used && !kept[i] &&
                    g_mhcStandWanted[i].stage.monitorIndex == placed[p].stage->monitorIndex &&
                    _wcsicmp(g_mhcStandWanted[i].stage.devicePath.c_str(), placed[p].stage->devicePath.c_str()) == 0 &&
                    g_mhcStandWanted[i].stage.isHdr == placed[p].stage->isHdr) {
                    slotOf[p] = i;
                    kept[i] = true;
                    break;
                }
        for (int i = 0; i < MAX_DWM_HOOK_MONITORS; i++)
            if (g_mhcStandWanted[i].used && !kept[i]) {
                g_mhcStandWanted[i] = MhcStandWanted{};
                changed = true;
            }
        for (size_t p = 0; p < placed.size(); p++) {
            const DwmHookMhcStandingStage& s = *placed[p].stage;
            int slot = slotOf[p];
            if (slot < 0) {
                for (int i = 0; i < MAX_DWM_HOOK_MONITORS && slot < 0; i++)
                    if (!g_mhcStandWanted[i].used) slot = i;
                if (slot < 0) continue;   // (cannot happen: at most MAX stages are placed)
            }
            MhcStandWanted& w = g_mhcStandWanted[slot];
            bool same = w.used && w.left == placed[p].left && w.top == placed[p].top &&
                        w.stage.lutSize == s.lutSize && memcmp(w.stage.applied, s.applied, sizeof(s.applied)) == 0;
            for (int ch = 0; ch < 3 && same; ch++)
                same = memcmp(w.stage.lut[ch].data(), s.lut[ch].data(), (size_t)s.lutSize * sizeof(float)) == 0;
            if (same) continue;
            w.used = true;
            w.stage = s;
            w.left = placed[p].left;
            w.top = placed[p].top;
            if (++g_mhcStandContentCounter == 0) ++g_mhcStandContentCounter;   // 0 means "empty slot"
            w.contentGen = g_mhcStandContentCounter;
            changed = true;
        }
        // Also when nothing changed but the mapping came back without a publish (it carries 0 while stages are wanted).
        bool any = false;
        for (const MhcStandWanted& w : g_mhcStandWanted) any = any || w.used;
        if (!changed && (g_mhcStandPublished.load() != 0) == (any && g_mhcStandPtr != nullptr)) return false;
        WriteWantedMhcStandingBlock();
    }
    // The config carries the generation; its render hash changes, so DWM re-composes the screen (a static desktop
    // shows the change too).
    UpdateDwmHookSharedConfig();
    return true;
}

bool DwmHookMhcStandingPublished(int monitorIndex, bool isHdr)
{
    std::lock_guard<std::recursive_mutex> lock(g_dwmInjectMutex);
    if (!g_mhcStandPtr || !g_sharedMemPtr || g_mhcStandPublished.load() == 0) return false;
    for (const MhcStandWanted& w : g_mhcStandWanted)
        if (w.used && w.stage.monitorIndex == monitorIndex && w.stage.isHdr == isHdr) return true;
    return false;
}

bool DwmHookMhcStandingShown(int monitorIndex, bool isHdr)
{
    std::lock_guard<std::recursive_mutex> lock(g_dwmInjectMutex);
    if (!g_mhcStandPtr || !g_sharedMemPtr || g_mhcStandPublished.load() == 0) return false;
    for (int i = 0; i < MAX_DWM_HOOK_MONITORS; i++) {
        const MhcStandWanted& w = g_mhcStandWanted[i];
        if (w.used && w.stage.monitorIndex == monitorIndex && w.stage.isHdr == isHdr)
            return (uint32_t)g_mhcStandPtr->ackGen[i] == w.contentGen;
    }
    return false;
}

bool ClearDwmHookMhcStandingFor(int monitorIndex, bool isHdr)
{
    {
        std::lock_guard<std::recursive_mutex> lock(g_dwmInjectMutex);
        bool found = false;
        for (MhcStandWanted& w : g_mhcStandWanted)
            if (w.used && w.stage.monitorIndex == monitorIndex && w.stage.isHdr == isHdr) {
                w = MhcStandWanted{};
                found = true;
            }
        if (!found) return false;
        WriteWantedMhcStandingBlock();
    }
    UpdateDwmHookSharedConfig();
    return true;
}

// ---------------------------------------------------------------------------
// FALD panel file live delivery (dwm_hook_config.h, "FALD panel file live delivery")
// ---------------------------------------------------------------------------
// The hook's answer must come within this many hook-watchdog ticks on which a present of the display was due (display
// on and attached; each tick also asks DWM for a recomposition) — else the host treats the delivery as not taken.
static const unsigned kFaldPanelAckTicks = 3;

bool DwmHookFaldPanelLiveSupported()
{
    return OpenDllObjectTrusted(DWM_HOOK_FALD_PANEL_LIVE_EVENT);   // made by the DLL, not by another account
}

// The resident hook can take a delivery now: injected by us with a known staging set, alive, a DLL that reads
// deliveries, and a shared config with the tuning tail (where the generations travel). g_dwmInjectMutex held.
static bool HookTakesFaldPanels(std::wstring* why)
{
    auto no = [why](const wchar_t* w) { if (why) *why = w; return false; };
    if (!g_sharedMemPtr) return no(L"no shared memory");
    if (g_sharedMemBytes != sizeof(DwmHookSharedConfigEx)) return no(L"shared memory without the tuning tail");
    if (!g_injectedSetValid) return no(L"the hook's staging set is unknown");
    if (!IsDwmHookActive()) return no(L"the hook is not resident");
    if (!DwmHookFaldPanelLiveSupported()) return no(L"the resident DLL predates live panel delivery");
    return true;
}

// Validate a panel file image as the DLL will build it (same parser, transfer vs mode) and against the display (the
// lattice must fit its frame, the zones must be sweepable): a file refused here never reaches the hook, and the caller
// falls back to the re-injection — the old outcome (layer off for that file) instead of the old file on screen.
// `display` = the display's desktop size is known (in the DXGI list): without it nothing can be checked — refused.
static bool ValidateFaldPanelForHook(const std::vector<char>& bytes, bool hdr, bool display, int width, int height,
                                     std::wstring& why)
{
    if (bytes.empty() || bytes.size() > DWM_HOOK_FALD_PANEL_MAX_BYTES) { why = L"implausible file size"; return false; }
    FaldPanelParams p;
    std::string err;
    if (!ParseFaldPanelParams(bytes.data(), bytes.size(), p, err)) {
        why = L"not a valid panel file (" + std::wstring(err.begin(), err.end()) + L")";
        return false;
    }
    if (!FaldTransferMatchesMode(p.transfer, hdr)) {
        why = hdr ? L"an SDR (gamma) fit for the HDR row" : L"an HDR (PQ) fit for the SDR row";
        return false;
    }
    if (!display) { why = L"the display is not in the current display list"; return false; }
    if (!FaldLatticeFits(p, width, height)) { why = L"its lattice does not fit the display"; return false; }
    if (FaldZoneSlices(p.cellW, p.cellH) > FALD_ZONE_SLICES_MAX) { why = L"its zones are too large to sweep"; return false; }
    return true;
}

static bool DisplaySizeAt(int left, int top, int& width, int& height)   // g_dwmInjectMutex held
{
    for (const auto& mi : EnumerateDxgiMonitors())
        if (mi.left == left && mi.top == top) { width = mi.w; height = mi.h; return true; }
    return false;
}

// Read (stamp first: a write that lands after it is seen as a change and delivered again). Called WITHOUT
// g_dwmInjectMutex: a slow or unreachable file never holds up state.get or the hook's other users.
static bool ReadFaldPanelFile(const std::wstring& path, std::vector<char>& bytes, unsigned long long& size,
                              unsigned long long& mtime, std::wstring& why)
{
    if (!FaldPanelFileStamp(path, size, mtime)) { why = L"the file cannot be read"; return false; }
    DWORD error = 0;
    if (!ReadWholeFile(path, bytes, &error)) {
        why = IsTransientFileError(error) ? L"the file is being written (try again)" : L"the file cannot be read";
        return false;
    }
    return true;
}

// Section + generation + config (g_dwmInjectMutex held, HookTakesFaldPanels checked, `bytes` validated). The host names
// the new file in the injected set at once (the live-layer reconcile must not re-inject for the path change) and takes
// that back if the hook's verdict says otherwise (CheckDwmHookFaldPanelVerdicts).
static bool PublishFaldPanel(int left, int top, bool hdr, const std::wstring& path, const std::vector<char>& bytes,
                             unsigned long long size, unsigned long long mtime, uint32_t* genOut, std::wstring& why)
{
    DwmHookSd sd;   // the Window Manager group maps it read + write (its verdict), nobody else (dwm_hook_security.h)
    if (!DwmHookObjectSd(sd, DwmHookObjectKind::SectionShared)) { why = L"security descriptor not built"; return false; }
    SECURITY_ATTRIBUTES& sa = *sd.Attributes();
    const unsigned long long total = FaldPanelBlobBytes(bytes.size());
    HANDLE section = nullptr;
    DwmHookFaldPanelBlob* view = nullptr;
    uint32_t gen = 0;
    for (int attempt = 0; attempt < 3 && !view; attempt++) {
        gen = ++g_faldPanelGenCounter;
        if (gen == 0) gen = ++g_faldPanelGenCounter;   // 0 = "the staged file" on the wire
        wchar_t name[96];
        swprintf_s(name, DWM_HOOK_FALD_PANEL_NAME_FMT, (unsigned long)GetCurrentProcessId(), (unsigned long)gen);
        section = CreateFileMappingW(INVALID_HANDLE_VALUE, &sa, PAGE_READWRITE, (DWORD)(total >> 32), (DWORD)total, name);
        if (!section) { why = L"section creation failed (" + std::to_wstring(GetLastError()) + L")"; return false; }
        if (GetLastError() == ERROR_ALREADY_EXISTS) {   // never write into a section someone else made: next name
            CloseHandle(section); section = nullptr;
            continue;
        }
        view = static_cast<DwmHookFaldPanelBlob*>(MapViewOfFile(section, FILE_MAP_WRITE, 0, 0, (SIZE_T)total));
        if (!view) { CloseHandle(section); section = nullptr; why = L"section map failed"; return false; }
    }
    if (!view) { why = L"no free section name"; return false; }
    if (!FaldPanelBlobWrite(view, (size_t)total, gen, left, top, hdr, bytes.data(), bytes.size())) {
        UnmapViewOfFile(view); CloseHandle(section);
        why = L"delivery block not written";
        return false;
    }

    HookFaldPanel& e = HookFaldPanelAt(left, top, hdr);
    HANDLE oldSection = e.section;                 // closed only once the new generation is published
    DwmHookFaldPanelBlob* oldView = e.view;
    e.section = section;
    e.view = view;
    e.track.Sent(path, gen);
    e.wantPath = path;
    e.wantSize = size; e.wantMtime = mtime; e.wantStampValid = true;
    e.wantHash = FaldPanelContentHash(bytes.data(), bytes.size()); e.wantHashValid = true;
    e.badValid = false; e.badPolls = 0; e.badWarned = false;
    e.fallbackOwed = false;                        // a newer file supersedes a fallback still owed for an older one
    e.epoch = ++g_faldPanelEpoch;
    SetInjectedFaldPath(left, top, hdr, path);

    UpdateDwmHookSharedConfig();   // publishes the generation (its render hash moves: DWM recomposes, the DLL takes it)
    if (oldView) UnmapViewOfFile(oldView);         // the superseded delivery (the DLL drops its own view when it
    if (oldSection) CloseHandle(oldSection);       // takes this one)
    std::wcout << L"[DWM Hook] FALD panel file delivered live: pos(" << left << L"," << top << L") "
               << (hdr ? L"HDR" : L"SDR") << L" gen " << gen << L", " << bytes.size() << L" bytes: " << path << std::endl;
    if (genOut) *genOut = gen;
    return true;
}

bool DeliverDwmHookFaldPanel(int left, int top, bool hdr, const std::wstring& path, std::wstring* why, uint32_t* gen)
{
    std::wstring w;
    auto fail = [&]() { if (why) *why = w; return false; };
    int width = 0, height = 0;
    bool display = false;
    {
        std::lock_guard<std::recursive_mutex> lock(g_dwmInjectMutex);
        if (!HookTakesFaldPanels(&w)) return fail();
        display = DisplaySizeAt(left, top, width, height);
    }
    // The file is read and parsed with the mutex released (the GUI thread still waits for it: the user just picked it,
    // as the transfer peek before this already read it).
    std::vector<char> bytes;
    unsigned long long size = 0, mtime = 0;
    if (!ReadFaldPanelFile(path, bytes, size, mtime, w) || !ValidateFaldPanelForHook(bytes, hdr, display, width, height, w))
        return fail();
    std::lock_guard<std::recursive_mutex> lock(g_dwmInjectMutex);
    if (!HookTakesFaldPanels(&w) || !PublishFaldPanel(left, top, hdr, path, bytes, size, mtime, gen, w)) return fail();
    return true;
}

bool ForgetDwmHookFaldPanel(int left, int top, bool hdr)
{
    std::lock_guard<std::recursive_mutex> lock(g_dwmInjectMutex);
    if (!HookTakesFaldPanels(nullptr)) return false;
    if (HookFaldPanel* e = FindHookFaldPanel(left, top, hdr)) {
        e->wantPath.clear();          // not watched for re-exports; what the hook holds there is inert (no path, no layer)
        e->badValid = false;
        e->fallbackOwed = false;
        e->track.final = true;        // no longer waited for: an unanswered delivery of it never falls back later
        e->epoch = ++g_faldPanelEpoch;
    }
    SetInjectedFaldPath(left, top, hdr, L"");
    return true;
}

static std::wstring FaldPanelVerdictText(uint32_t verdict)
{
    switch (verdict) {
    case DWM_HOOK_FALD_PANEL_ACK_REFUSED: return L"refused by the DWM hook";
    case DWM_HOOK_FALD_PANEL_ACK_BUILD_FAILED: return L"could not be built by the DWM hook";
    case FALD_PANEL_VERDICT_NO_ACK: return L"not taken by the DWM hook (no answer)";
    default: return L"not taken by the DWM hook";
    }
}

void CheckDwmHookFaldPanelVerdicts(bool watchdogTick, std::vector<DwmHookFaldPanelNotice>* notices, bool* wantRecompose)
{
    if (wantRecompose) *wantRecompose = false;
    std::lock_guard<std::recursive_mutex> lock(g_dwmInjectMutex);
    if (!g_sharedMemPtr) return;
    const bool presentsDue = watchdogTick && !DisplayOffOrOccluded();
    bool republish = false;
    for (HookFaldPanel& e : g_hookFaldPanels) {
        if (e.track.final || e.track.gen == 0) continue;
        uint32_t ackGen = 0, ackStatus = DWM_HOOK_FALD_PANEL_ACK_NONE;
        if (e.view) {
            // DLL writes ackStatus then release-fences before writing ackGen (SehWriteAck).
            // Read ackGen first with acquire fence, then ackStatus, then re-verify ackGen.
            const uint32_t g1 = *reinterpret_cast<const volatile uint32_t*>(&e.view->ackGen);
            std::atomic_thread_fence(std::memory_order_acquire);
            const uint32_t st = *reinterpret_cast<const volatile uint32_t*>(&e.view->ackStatus);
            std::atomic_thread_fence(std::memory_order_acquire);
            const uint32_t g2 = *reinterpret_cast<const volatile uint32_t*>(&e.view->ackGen);
            if (g1 == g2) { ackGen = g1; ackStatus = st; }
        }
        int w = 0, h = 0;
        const bool attached = DisplaySizeAt(e.left, e.top, w, h);
        const FaldPanelStep step = FaldPanelTrackStep(e.track, ackGen, ackStatus, presentsDue && attached, kFaldPanelAckTicks);
        DwmHookFaldPanelNotice n;
        n.left = e.left; n.top = e.top; n.hdr = e.hdr; n.gen = e.track.gen;
        switch (step) {
        case FaldPanelStep::None:
            // Unanswered on a tick on which a present of the attached, lit display is due: a static desktop presents
            // nothing, so ask DWM for one composition. Only while there is NO answer at all (a held, idle file has
            // answered: no full-screen window every tick, which would also drop G-Sync), and at most kFaldPanelAckTicks
            // times per delivery (then it is no_ack).
            if (wantRecompose && FaldPanelTrackWantsRecompose(e.track, watchdogTick, presentsDue, attached))
                *wantRecompose = true;
            continue;
        case FaldPanelStep::Ingested:
            n.kind = DwmHookFaldPanelNotice::Kind::LoadedIdle;
            break;
        case FaldPanelStep::Applied:
            n.kind = DwmHookFaldPanelNotice::Kind::Loaded;
            break;
        case FaldPanelStep::Failed: {
            // The hook holds what its verdict says, not the file sent: the staging set says so too, until the fallback.
            SetInjectedFaldPath(e.left, e.top, e.hdr, e.track.heldPath);
            e.epoch = ++g_faldPanelEpoch;
            // No answer: the generation is withdrawn from the config (FaldPanelTrackPublishedGen = 0), so a late ingest
            // cannot leave the hook holding a file the host says it does not.
            if (e.track.verdict == FALD_PANEL_VERDICT_NO_ACK) republish = true;
            // The old path: re-inject with the current file staged — only while that file is still the one wanted here
            // (a cleared or replaced path is not), and once per failed file stamp (a file that fails again after that
            // re-injection must not re-inject forever).
            const bool fallback = e.wantPath == e.track.sentPath &&
                                  g_faldPanelFallbacks.Allow(e.left, e.top, e.hdr, e.track.sentPath, e.wantSize, e.wantMtime);
            e.fallbackOwed = fallback;
            const std::wstring held = e.track.heldPath.empty() ? std::wstring(L"no file") : e.track.heldPath;
            n.kind = DwmHookFaldPanelNotice::Kind::Failed;
            n.text = L"FALD panel file " + FaldPanelVerdictText(e.track.verdict) + L": " + e.track.sentPath +
                     (fallback ? L" - re-injecting the DWM hook"
                               : L" - the hook keeps " + held + L" (no re-injection forced: this file already failed "
                                 L"after one; the next re-injection loads it again)");
            std::wcout << L"[DWM Hook] " << n.text << std::endl;
            break;
        }
        }
        if (notices) notices->push_back(n);
    }
    if (republish) UpdateDwmHookSharedConfig();
}

bool DwmHookFaldPanelVerdictPending()
{
    std::lock_guard<std::recursive_mutex> lock(g_dwmInjectMutex);
    for (const HookFaldPanel& e : g_hookFaldPanels)
        if (!e.track.final && e.track.gen != 0) return true;
    return false;
}

bool DwmHookFaldPanelFallbackOwed()
{
    std::lock_guard<std::recursive_mutex> lock(g_dwmInjectMutex);
    for (const HookFaldPanel& e : g_hookFaldPanels)
        if (e.fallbackOwed) return true;
    return false;
}

bool TakeDwmHookFaldPanelFallback()
{
    std::lock_guard<std::recursive_mutex> lock(g_dwmInjectMutex);
    bool owed = false;
    for (HookFaldPanel& e : g_hookFaldPanels)
        if (e.fallbackOwed) { owed = true; e.fallbackOwed = false; }
    return owed;
}

// ----- Re-export poll: files are stat'ed and read on a worker thread, never under g_dwmInjectMutex nor on the GUI
// thread (a panel file on an unreachable network share would stall both for the SMB timeout); the GUI thread only
// publishes what the worker found, after checking that nothing changed in between (the entry's epoch).
namespace {
struct FaldPollItem {
    int left = 0, top = 0;
    bool hdr = false;
    uint32_t epoch = 0;
    std::wstring path;
    unsigned long long size = 0, mtime = 0;
    bool stampValid = false;
    uint64_t hash = 0;
    bool hashValid = false;
    unsigned long long badSize = 0, badMtime = 0;
    bool badValid = false;
    bool display = false;
    int width = 0, height = 0;
};
struct FaldPollResult {
    FaldPollItem item;
    enum class Outcome { Touched, Refused, StillRefused, Deliver } outcome = Outcome::Touched;
    unsigned long long size = 0, mtime = 0;
    std::vector<char> bytes;
    std::wstring why;
};
std::atomic<bool> g_faldPollInFlight{ false };
}  // namespace

bool StartDwmHookFaldPanelPoll(void* notifyHwnd, unsigned int doneMsg)
{
    std::vector<FaldPollItem> items;
    {
        std::lock_guard<std::recursive_mutex> lock(g_dwmInjectMutex);
        if (!HookTakesFaldPanels(nullptr)) return false;
        for (const HookFaldPanel& e : g_hookFaldPanels) {
            if (e.wantPath.empty()) continue;
            FaldPollItem it;
            it.left = e.left; it.top = e.top; it.hdr = e.hdr; it.epoch = e.epoch;
            it.path = e.wantPath;
            it.size = e.wantSize; it.mtime = e.wantMtime; it.stampValid = e.wantStampValid;
            it.hash = e.wantHash; it.hashValid = e.wantHashValid;
            it.badSize = e.badSize; it.badMtime = e.badMtime; it.badValid = e.badValid;
            it.display = DisplaySizeAt(e.left, e.top, it.width, it.height);
            items.push_back(std::move(it));
        }
    }
    if (items.empty() || g_faldPollInFlight.exchange(true)) return false;   // one poll at a time (a stuck share: none)
    try {
        std::thread([items, notifyHwnd, doneMsg]() {
            auto* results = new std::vector<FaldPollResult>();
            for (const FaldPollItem& it : items) {
                unsigned long long size = 0, mtime = 0;
                if (!FaldPanelFileStamp(it.path, size, mtime)) continue;                     // gone / locked: next poll
                if (it.stampValid && size == it.size && mtime == it.mtime) continue;         // unchanged
                FaldPollResult r;
                r.item = it;
                r.size = size; r.mtime = mtime;
                if (it.badValid && size == it.badSize && mtime == it.badMtime) {
                    r.outcome = FaldPollResult::Outcome::StillRefused;
                    results->push_back(std::move(r));
                    continue;
                }
                DWORD error = 0;
                if (!ReadWholeFile(it.path, r.bytes, &error)) continue;   // being written / unreadable now: next poll,
                                                                           // never recorded as a bad file
                if (it.hashValid && FaldPanelContentHash(r.bytes.data(), r.bytes.size()) == it.hash) {
                    r.outcome = FaldPollResult::Outcome::Touched;          // same bytes: nothing to deliver
                    r.bytes.clear();
                } else if (!ValidateFaldPanelForHook(r.bytes, it.hdr, it.display, it.width, it.height, r.why)) {
                    r.outcome = FaldPollResult::Outcome::Refused;
                    r.bytes.clear();
                } else {
                    r.outcome = FaldPollResult::Outcome::Deliver;
                }
                results->push_back(std::move(r));
            }
            if (results->empty() || !PostMessageW(static_cast<HWND>(notifyHwnd), doneMsg, 0, reinterpret_cast<LPARAM>(results)))
                delete results;
            g_faldPollInFlight.store(false);
        }).detach();
    } catch (...) {
        g_faldPollInFlight.store(false);
        return false;
    }
    return true;
}

void FinishDwmHookFaldPanelPoll(intptr_t result, std::vector<DwmHookFaldPanelNotice>* notices, bool* delivered)
{
    if (delivered) *delivered = false;
    std::unique_ptr<std::vector<FaldPollResult>> results(reinterpret_cast<std::vector<FaldPollResult>*>(result));
    if (!results) return;
    std::lock_guard<std::recursive_mutex> lock(g_dwmInjectMutex);
    for (FaldPollResult& r : *results) {
        HookFaldPanel* e = FindHookFaldPanel(r.item.left, r.item.top, r.item.hdr);
        if (!e || e->epoch != r.item.epoch || e->wantPath != r.item.path) continue;   // changed meanwhile: next poll
        switch (r.outcome) {
        case FaldPollResult::Outcome::Touched:
            e->wantSize = r.size; e->wantMtime = r.mtime; e->wantStampValid = true;
            e->epoch = ++g_faldPanelEpoch;
            break;
        case FaldPollResult::Outcome::Refused:
            // Half-written (an export in progress) or wrong: the hook keeps its file; re-read only once it changes.
            e->badSize = r.size; e->badMtime = r.mtime; e->badValid = true;
            e->badPolls = 0; e->badWarned = false;
            e->epoch = ++g_faldPanelEpoch;
            std::wcout << L"[DWM Hook] FALD panel file changed on disk but not delivered (" << r.why << L"): "
                       << r.item.path << std::endl;
            break;
        case FaldPollResult::Outcome::StillRefused:
            // The same refused stamp again: not an export in progress. Said once.
            if (++e->badPolls >= 2 && !e->badWarned) {
                e->badWarned = true;
                DwmHookFaldPanelNotice n;
                n.kind = DwmHookFaldPanelNotice::Kind::Failed;
                n.left = e->left; n.top = e->top; n.hdr = e->hdr;
                n.text = L"FALD panel file changed on disk but is not usable here (the hook keeps its file): " + r.item.path;
                if (notices) notices->push_back(n);
            }
            break;
        case FaldPollResult::Outcome::Deliver: {
            std::wstring why;
            uint32_t gen = 0;
            if (!HookTakesFaldPanels(&why) ||
                !PublishFaldPanel(r.item.left, r.item.top, r.item.hdr, r.item.path, r.bytes, r.size, r.mtime, &gen, why)) {
                // Section creation / a hook not taking deliveries right now: nothing recorded, the next poll retries.
                std::wcout << L"[DWM Hook] FALD panel file re-export not delivered yet (" << why << L"): "
                           << r.item.path << std::endl;
                break;
            }
            if (delivered) *delivered = true;
            break;
        }
        }
    }
}

void DiscardDwmHookFaldPanelPoll(intptr_t result)
{
    delete reinterpret_cast<std::vector<FaldPollResult>*>(result);
}

std::vector<DwmHookFaldPanelState> DwmHookFaldPanels()
{
    std::lock_guard<std::recursive_mutex> lock(g_dwmInjectMutex);
    std::vector<DwmHookFaldPanelState> out;
    for (const HookFaldPanel& e : g_hookFaldPanels) {
        FaldPanelTrack t = e.track;   // the latest answer, read without acting on it (that is the GUI thread's job)
        if (!t.final && t.gen != 0 && e.view)
            FaldPanelTrackStep(t, e.view->ackGen, e.view->ackStatus, false, kFaldPanelAckTicks);
        DwmHookFaldPanelState s;
        s.left = e.left; s.top = e.top; s.hdr = e.hdr;
        s.heldPath = t.heldPath; s.heldGen = t.heldGen;
        s.sentPath = t.sentPath; s.sentGen = t.gen;
        s.wantPath = e.wantPath;
        s.status = t.gen == 0 ? "staged"
                 : t.verdict == DWM_HOOK_FALD_PANEL_ACK_INGESTED ? "ingested"
                 : t.verdict == DWM_HOOK_FALD_PANEL_ACK_APPLIED ? "applied"
                 : t.verdict == DWM_HOOK_FALD_PANEL_ACK_REFUSED ? "refused"
                 : t.verdict == DWM_HOOK_FALD_PANEL_ACK_BUILD_FAILED ? "build_failed"
                 : t.verdict == FALD_PANEL_VERDICT_NO_ACK ? "no_ack"
                 : "delivered";
        out.push_back(s);
    }
    return out;
}

// ---------------------------------------------------------------------------
// Twin-panel routing file (25H2) — the DLL writes it, the host reads/rewrites it.
// Plain text, one record per line (format documented in dwm_hook_config.h).
// ---------------------------------------------------------------------------
// The dwm.exe of the host's own session (each interactive session has one; the host injects into
// all of them, and each keeps its own pid-suffixed routing file).
static DWORD SessionDwmPid()
{
    DWORD mine = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &mine);
    DWORD fallback = 0;
    for (DWORD p : FindProcessesByName(L"dwm.exe")) {
        DWORD sid = 0;
        if (ProcessIdToSessionId(p, &sid) && sid == mine) return p;
        if (!fallback) fallback = p;
    }
    return fallback;
}

// The routing file's name in hook\ (the DLL writes it there: shared/dwm_hook_paths.h).
static std::wstring RoutingFileName()
{
    wchar_t name[96];
    swprintf_s(name, DWM_HOOK_ROUTING_NAME_FMT_W, (unsigned long)SessionDwmPid());
    return name;
}

// Is the dwm.exe that wrote the file still the running one? Context pointers only mean
// something inside that process' lifetime.
static bool DwmSessionAlive(unsigned long pid, unsigned long high, unsigned long low)
{
    for (DWORD p : FindProcessesByName(L"dwm.exe")) {
        if (p != pid) continue;
        HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, p);
        if (!h) return true;   // exists but cannot be queried — do not call it stale on a guess
        FILETIME c = {}, e = {}, k = {}, u = {};
        bool ok = GetProcessTimes(h, &c, &e, &k, &u) != 0;
        CloseHandle(h);
        if (!ok) return true;
        return c.dwHighDateTime == high && c.dwLowDateTime == low;
    }
    return false;
}

static std::string NormalizeCtx(std::string s)
{
    if (s.size() > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s = s.substr(2);
    for (auto& ch : s) ch = (char)std::tolower((unsigned char)ch);
    return s;
}

// The hook's write folder (hook\), checked, for the routing file. Never created here (only an injection makes the
// folder): no folder, or one that is not ours, = no routing file.
static bool OpenHookWriteFolder(HookFolder& folder)
{
    bool notFound = false;
    const std::wstring why = OpenHookFolder(HookFolderLayoutUnder(ProgramDataFolder()), HookFolderPolicy::Product(),
                                            /*create=*/false, folder, &notFound);
    if (!why.empty() && !notFound) {
        static bool s_warned = false;   // state.get reads this often: once per process
        if (!s_warned) std::wcerr << L"[DWM Hook] Routing file not used: " << why << std::endl;
        s_warned = true;
    }
    return why.empty();
}

DwmHookRouting ReadDwmHookRouting()
{
    std::lock_guard<std::recursive_mutex> lock(g_dwmInjectMutex);
    DwmHookRouting r;
    HookFolder folder;
    if (!OpenHookWriteFolder(folder)) return r;
    HANDLE f = INVALID_HANDLE_VALUE;
    if (OpenChildAt(folder.hook.get(), RoutingFileName(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                    kNtFileOpen, kNtNonDirectoryFile, f))
        return r;
    std::string text;
    char buf[4096];
    DWORD got = 0;
    while (text.size() < (1u << 20) && ReadFile(f, buf, sizeof(buf), &got, nullptr) && got > 0) text.append(buf, got);
    CloseHandle(f);
    unsigned long pid = 0, high = 0, low = 0;
    bool haveSession = false;
    size_t pos = 0;
    while (pos < text.size()) {
        size_t eol = text.find('\n', pos);
        if (eol == std::string::npos) eol = text.size();
        const std::string lineStr = text.substr(pos, (std::min)(eol - pos, (size_t)255));
        pos = eol + 1;
        const char* line = lineStr.c_str();
        int version = 0, l = 0, t = 0, w = 0, h = 0, bpc = 0, confirmed = 0;
        char ctx[40] = {0}, method[16] = {0};
        if (sscanf_s(line, DWM_HOOK_ROUTING_MAGIC " %d", &version) == 1) continue;
        if (sscanf_s(line, "session %lu %lu %lu", &pid, &high, &low) == 3) { haveSession = true; continue; }
        if (sscanf_s(line, "mon %d %d %d %d %d", &l, &t, &w, &h, &bpc) == 5) {
            r.monitors.push_back({l, t, w, h, bpc});
            continue;
        }
        if (sscanf_s(line, "confirmed %d", &confirmed) == 1) { r.confirmed = confirmed != 0; continue; }
        int n = sscanf_s(line, "ctx %39s %d %d %15s", ctx, (unsigned)sizeof(ctx), &l, &t, method, (unsigned)sizeof(method));
        if (n >= 3) {
            DwmHookRoutingEntry e;
            e.ctx = NormalizeCtx(ctx);
            e.left = l; e.top = t;
            e.method = n >= 4 ? method : "unknown";
            r.entries.push_back(e);
            continue;
        }
    }
    if (!haveSession) return r;   // not a routing file we understand
    r.present = true;
    r.session = std::to_string(pid) + "-" + std::to_string(high) + "-" + std::to_string(low);
    r.stale = !DwmSessionAlive(pid, high, low);
    return r;
}

bool WriteDwmHookRouting(const DwmHookRouting& r)
{
    std::lock_guard<std::recursive_mutex> lock(g_dwmInjectMutex);
    unsigned long pid = 0, high = 0, low = 0;
    if (sscanf_s(r.session.c_str(), "%lu-%lu-%lu", &pid, &high, &low) != 3) return false;
    HookFolder folder;
    if (!OpenHookWriteFolder(folder)) return false;
    std::string text;
    char line[160];
    snprintf(line, sizeof(line), "%s 1\n", DWM_HOOK_ROUTING_MAGIC); text += line;
    snprintf(line, sizeof(line), "session %lu %lu %lu\n", pid, high, low); text += line;
    for (const auto& m : r.monitors) {
        snprintf(line, sizeof(line), "mon %d %d %d %d %d\n", m.left, m.top, m.width, m.height, m.bpc);
        text += line;
    }
    snprintf(line, sizeof(line), "confirmed %d\n", r.confirmed ? 1 : 0); text += line;
    for (const auto& e : r.entries)
        text += "ctx " + e.ctx + " " + std::to_string(e.left) + " " + std::to_string(e.top) + " " + e.method + "\n";
    // Overwritten in place (a DWM-created file keeps its owner and its rights: dwm.exe keeps writing it), or created
    // new with hook\'s inherited ACEs. In the checked folder, by handle.
    HANDLE f = INVALID_HANDLE_VALUE;
    const DWORD e = OpenChildAt(folder.hook.get(), RoutingFileName(), GENERIC_WRITE, FILE_SHARE_READ, kNtFileOverwriteIf,
                                kNtNonDirectoryFile, f);
    if (e) {
        std::wcerr << L"[DWM Hook] WARNING: cannot rewrite the routing file (error " << e << L")" << std::endl;
        return false;
    }
    DWORD wrote = 0;
    const bool ok = WriteFile(f, text.data(), (DWORD)text.size(), &wrote, nullptr) && wrote == text.size();
    CloseHandle(f);
    return ok;
}

bool ClearDwmHookRouting()
{
    std::lock_guard<std::recursive_mutex> lock(g_dwmInjectMutex);
    HookFolder folder;
    bool notFound = false;
    const std::wstring why = OpenHookFolder(HookFolderLayoutUnder(ProgramDataFolder()), HookFolderPolicy::Product(),
                                            /*create=*/false, folder, &notFound);
    if (notFound) return true;     // no folder: no file
    if (!why.empty()) return false;
    const DWORD e = DeleteChildAt(folder.hook.get(), RoutingFileName());
    return e == 0 || e == ERROR_FILE_NOT_FOUND;
}

std::wstring SwapDwmHookRouting(DwmHookRouting& r, int left, int top)
{
    const DwmHookRoutingMon* self = nullptr;
    for (const auto& m : r.monitors)
        if (m.left == left && m.top == top) { self = &m; break; }
    if (!self)
        return L"monitor at (" + std::to_wstring(left) + L"," + std::to_wstring(top) +
               L") is not in the hook's recorded topology";
    std::vector<const DwmHookRoutingMon*> twins;
    for (const auto& m : r.monitors) {
        if (&m == self) continue;
        if (m.width == self->width && m.height == self->height && m.bpc == self->bpc) twins.push_back(&m);
    }
    if (twins.empty())
        return L"monitor has no indistinguishable twin — its routing is not an order-match";
    if (twins.size() > 1)
        return L"monitor has " + std::to_wstring(twins.size()) +
               L" indistinguishable twins — use action 'assign' with explicit entries";
    const DwmHookRoutingMon* other = twins[0];
    int moved = 0;
    for (auto& e : r.entries) {
        if (e.left == self->left && e.top == self->top) { e.left = other->left; e.top = other->top; moved++; }
        else if (e.left == other->left && e.top == other->top) { e.left = self->left; e.top = self->top; moved++; }
    }
    if (moved == 0)
        return L"no overlay context is recorded at either position — nothing to swap";
    return {};
}

void InvalidateDxgiMonitorCache()
{
    std::lock_guard<std::recursive_mutex> lock(g_dwmInjectMutex);
    g_dxgiCacheValid = false;
}

bool DwmHookHasTwinMonitors()
{
    std::lock_guard<std::recursive_mutex> lock(g_dwmInjectMutex);
    const auto& mons = EnumerateDxgiMonitors();
    for (size_t i = 0; i < mons.size(); i++)
        for (size_t j = i + 1; j < mons.size(); j++)
            if (mons[i].w == mons[j].w && mons[i].h == mons[j].h && mons[i].bpc == mons[j].bpc) return true;
    return false;
}

std::vector<std::vector<DwmHookTwinPos>> DwmHookTwinGroups()
{
    std::lock_guard<std::recursive_mutex> lock(g_dwmInjectMutex);
    const auto& mons = EnumerateDxgiMonitors();
    std::vector<std::vector<DwmHookTwinPos>> groups;
    std::vector<bool> taken(mons.size(), false);
    for (size_t i = 0; i < mons.size(); i++) {
        if (taken[i]) continue;
        std::vector<DwmHookTwinPos> g = { DwmHookTwinPos{ mons[i].left, mons[i].top } };
        for (size_t j = i + 1; j < mons.size(); j++) {
            if (taken[j] || mons[i].w != mons[j].w || mons[i].h != mons[j].h || mons[i].bpc != mons[j].bpc) continue;
            g.push_back(DwmHookTwinPos{ mons[j].left, mons[j].top });
            taken[j] = true;
        }
        if (g.size() > 1) groups.push_back(std::move(g));
    }
    return groups;
}
