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
#include "desktoplut_ipc_server.h" // IsCalibrationSessionActive
#include "uninstall_win.h"         // uninst::UninstallRan: no MHC swap after a remove-everything
#include "fald.h"
#include "lut.h"   // LoadLUT + SerializeBinaryLut: the staged LUT is the host's parse
#include "../shared/dwm_hook_lut_bin.h"   // the staged LUT's format and name (.dlut)
#include "dwmcore_scan.h"   // the pre-flight: the hook's anchor patterns in the on-disk dwmcore
#include "dwm_symbol_resolver.h" // 3-tier symbol resolver -> luts\resolution.dat
#include "whitelist.h"      // IsMonitorVrrPassthrough
#include "displayconfig.h"  // QueryDisplayColorMode: authoritative ACM SDR detection
#include "../shared/dwm_hook_paths.h"
#include "../shared/dwm_hook_security.h"
#include "../shared/cat16_warmth.h"
#include "dwm_hook_staging.h"   // the hook folder (%ProgramData%\DesktopLUT) and the by-handle file operations

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <tlhelp32.h>
#include <aclapi.h>                    // SetSecurityInfo: our DACL on a named object an older version made
#include <sddl.h>                      // ConvertSidToStringSidW: dwm.exe's account in the log
#include <dxgi1_6.h>
#include <dwmapi.h>                    // DwmFlush: the FALD settle kicker's composition pacing
#pragma comment(lib, "dwmapi.lib")
#include <wtsapi32.h>                  // WTSEnumerateProcessesW: session-matched dwm.exe PID without SeDebugPrivilege
#pragma comment(lib, "Wtsapi32.lib")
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
// Parsed lattice + starfield facts of a hook panel file, computed ONCE from the in-memory bytes when staged or
// delivered (never re-read from disk under g_dwmInjectMutex).
struct HookFaldPanelInfo {
    bool ok = false;
    unsigned int cols = 0, rows = 0, sub = 0, wt = 0, ht = 0, we = 0, he = 0;
    FaldStarPanelFacts starFacts;
};

static HookFaldPanelInfo ParseHookFaldPanelInfo(const void* data, size_t bytes) {
    HookFaldPanelInfo out;
    if (!data || bytes == 0) return out;
    FaldPanelParams p;
    std::string err;
    if (!ParseFaldPanelParams(data, bytes, p, err)) return out;
    out.cols = p.cols; out.rows = p.rows; out.sub = p.sub;
    out.wt = 2 * p.reachTrueC + 1; out.ht = 2 * p.reachTrueR + 1;
    out.we = 2 * p.reachEstC + 1; out.he = 2 * p.reachEstR + 1;
    out.starFacts = FaldStarPanelFactsFrom(p);
    out.ok = true;
    return out;
}

struct HookFaldPanel {
    int left = 0, top = 0;
    bool hdr = false;
    FaldPanelTrack track;                       // held / base / sent file + the hook's verdict on the last delivery
    std::wstring wantPath;                      // the file staged or sent last ("" = none wanted any more: inert)
    unsigned long long wantSize = 0, wantMtime = 0;   // its stamp, taken BEFORE it was read (a later write re-delivers)
    bool wantStampValid = false;
    uint64_t wantHash = 0;                      // its content (a touch-only mtime change re-delivers nothing)
    bool wantHashValid = false;
    HookFaldPanelInfo baseInfo;                 // parsed from the bytes of track.basePath (last staged or APPLIED file)
    HookFaldPanelInfo heldInfo;                 // parsed from the bytes the DLL currently holds (staged, INGESTED, or APPLIED)
    HookFaldPanelInfo sentInfo;                 // parsed from the bytes of the active/in-flight delivery (reverts to heldInfo on failure)
    uint32_t infoEpoch = 0;                     // host-wide monotonic stamp (++g_faldPanelInfoEpoch) whenever active info changes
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
static uint32_t g_faldPanelInfoEpoch = 0;       // host-wide monotonic epoch for HookFaldPanel::infoEpoch (never repeats across re-injections)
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

// The injected set names, for (left, top) and `hdr`, the panel file / 3D LUT the hook holds there. An entry left
// with no file at all stages nothing: DwmHookStagingSetsEqual treats it as absent. g_dwmInjectMutex held.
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

static void SetInjectedLutPath(int left, int top, bool hdr, const std::wstring& path) {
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
    (hdr ? entry->hdrLutPath : entry->sdrLutPath) = path;
}

static std::wstring GetInjectedLutPath(int left, int top, bool hdr) {
    for (const DwmHookMonitorLUT& e : g_injectedSet)
        if (e.left == left && e.top == top) return hdr ? e.hdrLutPath : e.sdrLutPath;
    return L"";
}

// Hot 3D LUT deliveries held by the resident hook, per (position, mode). Under g_dwmInjectMutex.
// Reset on every injection (the DLL starts over from the staged .dlut files) and when shared memory closes.
struct HookLiveLut {
    int left = 0, top = 0;
    bool hdr = false;
    uint32_t gen = 0;              // the generation the shared config publishes here (0 = none: withdrawn after a
                                   // timeout, the hook is back on what it staged until the owed re-injection)
    HANDLE section = nullptr;
    DwmHookLutBlob* view = nullptr;
    bool pending = false;          // awaiting DLL ackGen == gen
    unsigned polls = 0;            // watchdog ticks elapsed without ack
    bool fallbackOwed = false;     // refused or timed out -> caller re-injects
    std::wstring sentPath;         // path published in `gen` (empty = clear)
    std::wstring prevPath;         // path held prior to `gen` (restored on refusal/timeout)
    // What DwmHookLutAckStatus answers once the verdict is folded in (the section is closed then, and `gen` may be
    // withdrawn): the last generation delivered here and its verdict (DWM_HOOK_LUT_ACK_NONE while it is pending).
    uint32_t sentGen = 0;
    uint32_t verdict = DWM_HOOK_LUT_ACK_NONE;
};
static std::vector<HookLiveLut> g_hookLiveLuts;
static uint32_t g_liveLutGenCounter = 0;
// Every generation up to this one was delivered to a hook whose shared memory has been torn down since (a stop or a
// re-injection: ResetHookLiveLuts). Such a delivery can no longer be acknowledged: DwmHookLutAckStatus says REFUSED.
static uint32_t g_liveLutTornDownGen = 0;

static void CloseHookLiveLutSection(HookLiveLut& e) {
    if (e.view) { UnmapViewOfFile(e.view); e.view = nullptr; }
    if (e.section) { CloseHandle(e.section); e.section = nullptr; }
}

static void ResetHookLiveLuts() {
    for (HookLiveLut& e : g_hookLiveLuts) CloseHookLiveLutSection(e);
    g_hookLiveLuts.clear();
    g_liveLutTornDownGen = g_liveLutGenCounter;
}

static HookLiveLut& HookLiveLutAt(int left, int top, bool hdr) {
    for (HookLiveLut& e : g_hookLiveLuts)
        if (e.left == left && e.top == top && e.hdr == hdr) return e;
    HookLiveLut e;
    e.left = left; e.top = top; e.hdr = hdr;
    g_hookLiveLuts.push_back(e);
    return g_hookLiveLuts.back();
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
// `active`: the thread wears an impersonation token of either kind. `isSystemToken`: that token is another process's
// NT AUTHORITY\SYSTEM token (ElevateToSystemFallback) — true ONLY then. The usual token is this process's own
// (ImpersonateSelf with SeDebugPrivilege enabled, TryEnableThreadSeDebugPrivilege): the same user, so work that must
// never run as SYSTEM (dbghelp's PDB lookup in the hook folder's symbol cache) is still allowed under it.
struct SystemImpersonationGuard {
    bool active = false;
    bool isSystemToken = false;
    ~SystemImpersonationGuard() { if (active) RevertToSelf(); }
    void engage(bool systemToken = false) { active = true; isSystemToken = systemToken; }
    void disengage() { if (active) { RevertToSelf(); active = false; } isSystemToken = false; }
};

// Verify an opened token's user SID is NT AUTHORITY\SYSTEM (S-1-5-18), locale-independent.
static bool TokenIsLocalSystem(HANDLE hToken)
{
    BYTE tokenUserBuf[256]{};
    DWORD needed = 0;
    if (!GetTokenInformation(hToken, TokenUser, tokenUserBuf, sizeof(tokenUserBuf), &needed))
        return false;
    PSID tokenSid = reinterpret_cast<TOKEN_USER*>(tokenUserBuf)->User.Sid;
    return EqualSid(tokenSid, DwmHookSidSystem()) != FALSE;
}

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

// Enable SeDebugPrivilege ONLY on a thread impersonation token (via ImpersonateSelf + OpenThreadToken),
// never permanently on the process token so child processes (DLC workers, tools) do not inherit it enabled.
// Caller engages `impGuard` on success so RevertToSelf() drops the thread token when dwm.exe access ends.
static bool TryEnableThreadSeDebugPrivilege()
{
    if (!ImpersonateSelf(SecurityImpersonation)) return false;
    HANDLE hToken = nullptr;
    if (!OpenThreadToken(GetCurrentThread(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, FALSE, &hToken)) {
        RevertToSelf();
        return false;
    }
    LUID luid{};
    bool ok = false;
    if (LookupPrivilegeValueW(nullptr, SE_DEBUG_NAME, &luid)) {
        TOKEN_PRIVILEGES tp{};
        tp.PrivilegeCount = 1;
        tp.Privileges[0].Luid = luid;
        tp.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
        if (AdjustTokenPrivileges(hToken, FALSE, &tp, sizeof(tp), nullptr, nullptr) &&
            GetLastError() == ERROR_SUCCESS) {
            ok = true;
        }
    }
    CloseHandle(hToken);
    if (!ok) RevertToSelf();
    return ok;
}

// Check whether the current token can directly open a live dwm.exe with PROCESS_ALL_ACCESS
// and snapshot its modules.
static bool CanAccessDwmDirectly()
{
    auto dwmPids = FindProcessesByName(L"dwm.exe");
    if (dwmPids.empty()) return true;   // nothing to open yet; caller handles empty list
    for (DWORD pid : dwmPids) {
        HANDLE hProc = OpenProcess(PROCESS_ALL_ACCESS, FALSE, pid);
        if (!hProc) continue;
        const bool isDwm = IsSystem32Image(hProc, L"dwm.exe");
        CloseHandle(hProc);
        if (!isDwm) continue;
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
        if (snap != INVALID_HANDLE_VALUE) {
            CloseHandle(snap);
            return true;
        }
    }
    return false;
}

// Fallback SYSTEM impersonation when SeDebugPrivilege is unavailable or stripped.
// Never opens lsass.exe (which trips EDR heuristics and fails under LSA RunAsPPL).
// Instead tries verified %SystemRoot%\System32\ non-PPL SYSTEM processes whose token
// user SID is S-1-5-18 and actually grants OpenProcess access to dwm.exe (skipping restricted service tokens).
static std::wstring ElevateToSystemFallback()
{
    struct Candidate {
        const wchar_t* exe;
        bool requireSession0;
    };
    static const Candidate kCandidates[] = {
        { L"winlogon.exe", false },
        { L"spoolsv.exe",  true  },
        { L"svchost.exe",  true  },
    };

    for (const Candidate& cand : kCandidates) {
        auto pids = FindProcessesByName(cand.exe);
        for (DWORD pid : pids) {
            if (cand.requireSession0) {
                DWORD sessionId = (DWORD)-1;
                if (!ProcessIdToSessionId(pid, &sessionId) || sessionId != 0) continue;
            }
            HANDLE hProcess = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
            if (!hProcess) continue;
            if (!IsSystem32Image(hProcess, cand.exe)) {
                CloseHandle(hProcess);
                continue;
            }
            HANDLE hToken = nullptr;
            if (!OpenProcessToken(hProcess, TOKEN_DUPLICATE | TOKEN_IMPERSONATE | TOKEN_QUERY, &hToken)) {
                CloseHandle(hProcess);
                continue;
            }
            CloseHandle(hProcess);
            if (!TokenIsLocalSystem(hToken)) {
                CloseHandle(hToken);
                continue;
            }

            HANDLE hDupToken = nullptr;
            const BOOL dupOk = DuplicateTokenEx(hToken, TOKEN_ALL_ACCESS, nullptr,
                                                SecurityImpersonation, TokenImpersonation, &hDupToken);
            CloseHandle(hToken);
            if (!dupOk || !hDupToken) continue;

            const BOOL setOk = SetThreadToken(nullptr, hDupToken);
            CloseHandle(hDupToken);
            if (!setOk) continue;

            // Double-check thread token SID is S-1-5-18 AND can actually open dwm.exe (reject restricted service tokens).
            HANDLE hThreadToken = nullptr;
            bool usable = false;
            if (OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &hThreadToken)) {
                usable = TokenIsLocalSystem(hThreadToken) && CanAccessDwmDirectly();
                CloseHandle(hThreadToken);
            }
            if (usable) {
                std::wcout << L"[DWM Hook] Fallback SYSTEM impersonation via System32\\" << cand.exe << L" OK" << std::endl;
                return {};
            }
            RevertToSelf();
        }
    }

    return L"Failed to obtain SeDebugPrivilege or a usable non-PPL SYSTEM token (winlogon/spoolsv/svchost): " + GetLastErrorString();
}

// Acquire access to dwm.exe: prefer thread-scoped SeDebugPrivilege + direct OpenProcess (PPL-safe, no token theft,
// dropped automatically via impGuard / RevertToSelf so child processes never inherit it); fall back to non-PPL
// SYSTEM impersonation only if direct access is denied.
static std::wstring AcquireDwmAccess(SystemImpersonationGuard& impGuard)
{
    if (TryEnableThreadSeDebugPrivilege()) {
        if (CanAccessDwmDirectly()) {
            impGuard.engage(/*systemToken=*/false);   // this process's own token, SeDebugPrivilege enabled
            std::wcout << L"[DWM Hook] Direct dwm.exe access via thread-scoped SeDebugPrivilege OK" << std::endl;
            return {};
        }
        RevertToSelf();
    }
    std::wcout << L"[DWM Hook] Direct dwm.exe access unavailable, falling back to non-PPL SYSTEM impersonation..." << std::endl;
    std::wstring err = ElevateToSystemFallback();
    if (err.empty()) impGuard.engage(/*systemToken=*/true);   // the ONLY path that wears a SYSTEM token
    return err;
}

// Machine-wide hook ownership mutex (Global\DesktopLUT_DwmHook_Owner).
// Prevents two elevated DesktopLUT instances in different sessions (Fast User Switching / RDP)
// from colliding on Global\DesktopLUT_DwmHook_Config or mutually ejecting each other's DLL.
// Held on a dedicated owner thread (Win32 mutexes have thread affinity) and released cleanly on uninject
// or automatically abandoned by the kernel if this process exits/crashes.
static HANDLE g_hookOwnerThread = nullptr;
static HANDLE g_hookOwnerReady = nullptr;
static HANDLE g_hookOwnerRelease = nullptr;
static std::atomic<int> g_hookOwnerHeld{ 0 };   // 1 = held by this process, -1 = held by another session / failed

static DWORD WINAPI HookOwnerThreadProc(LPVOID)
{
    bool existed = false;
    HANDLE m = CreateHookObject(
        DwmHookObjectKind::HostOnlyMutex, L"DWM hook ownership mutex",
        [](SECURITY_ATTRIBUTES* sa) { return CreateMutexW(sa, FALSE, L"Global\\DesktopLUT_DwmHook_Owner"); },
        &existed);
    bool held = false;
    if (m) {
        const DWORD w = WaitForSingleObject(m, 0);
        held = (w == WAIT_OBJECT_0 || w == WAIT_ABANDONED);
    }
    g_hookOwnerHeld.store(held ? 1 : -1);
    SetEvent(g_hookOwnerReady);
    if (!held) {
        if (m) CloseHandle(m);
        return 0;
    }
    WaitForSingleObject(g_hookOwnerRelease, INFINITE);
    ReleaseMutex(m);
    CloseHandle(m);
    g_hookOwnerHeld.store(0);
    return 0;
}

// Must be called under g_dwmInjectMutex.
static bool AcquireDwmHookOwnership()
{
    if (g_hookOwnerHeld.load() > 0 && g_hookOwnerThread) return true;
    if (g_hookOwnerThread) {
        WaitForSingleObject(g_hookOwnerThread, 5000);
        CloseHandle(g_hookOwnerThread);
        g_hookOwnerThread = nullptr;
    }
    if (!g_hookOwnerReady) g_hookOwnerReady = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!g_hookOwnerRelease) g_hookOwnerRelease = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!g_hookOwnerReady || !g_hookOwnerRelease) return false;
    ResetEvent(g_hookOwnerReady);
    ResetEvent(g_hookOwnerRelease);
    g_hookOwnerHeld.store(0);
    g_hookOwnerThread = CreateThread(nullptr, 0, HookOwnerThreadProc, nullptr, 0, nullptr);
    if (!g_hookOwnerThread) return false;
    WaitForSingleObject(g_hookOwnerReady, 5000);
    if (g_hookOwnerHeld.load() > 0) return true;
    // Signal release BEFORE joining so a worker that acquires the mutex right after timeout does not park forever.
    SetEvent(g_hookOwnerRelease);
    WaitForSingleObject(g_hookOwnerThread, 5000);
    CloseHandle(g_hookOwnerThread);
    g_hookOwnerThread = nullptr;
    g_hookOwnerHeld.store(0);
    return false;
}

// Must be called under g_dwmInjectMutex.
static void ReleaseDwmHookOwnership()
{
    if (!g_hookOwnerThread) {
        g_hookOwnerHeld.store(0);
        return;
    }
    if (g_hookOwnerRelease) SetEvent(g_hookOwnerRelease);
    WaitForSingleObject(g_hookOwnerThread, 5000);
    CloseHandle(g_hookOwnerThread);
    g_hookOwnerThread = nullptr;
    g_hookOwnerHeld.store(0);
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

// Cached DXGI + DisplayConfig monitor info — refreshed on InjectDwmHook and InvalidateDxgiMonitorCache.
// Must be accessed under g_dwmInjectMutex.
// rotation: DXGI_MODE_ROTATION (desktop orientation); a FALD view's exempt rects are mirrored for an upside-down monitor.
struct DxgiMonInfo {
    int left = 0, top = 0, w = 0, h = 0, bpc = 0;
    bool hdr = false;
    bool acmSdr = false;
    float refreshMs = 0.0f;
    int rotation = 0;
    // CP2 deterministic DisplayConfig identity (matches IOverlaySwapChain::vt[27]/vt[28]/vt[29] on 25H2):
    uint32_t adapterLuidLow = 0;
    int32_t  adapterLuidHigh = 0;
    uint32_t vidPnSourceId = 0;
    uint32_t vidPnTargetId = 0;
    bool     identityValid = false;
    uint32_t linkBpc = 0;        // Wire bits-per-color (DisplayConfig advanced color info -> DXGI BitsPerColor fallback)
    float    sdrWhiteNits = 80.0f;
};
static std::vector<DxgiMonInfo> g_cachedDxgiMons;
static bool g_dxgiCacheValid = false;
static std::atomic<bool> g_anyDxgiMonitorFp16{ false };
static std::atomic<bool> g_anyDxgiMonitorHdr{ false };       // written together with ...Fp16, valid under the same flag
static std::atomic<bool> g_anyDxgiMonitorFp16Known{ false };

struct DisplayConfigPathMeta {
    int left = 0, top = 0;
    uint32_t adapterLuidLow = 0;
    int32_t  adapterLuidHigh = 0;
    uint32_t vidPnSourceId = 0;
    uint32_t vidPnTargetId = 0;
    float    refreshMs = 0.0f;
    uint32_t linkBpc = 0;
    float    sdrWhiteNits = 80.0f;
    bool     acmSdr = false;
};

// Single QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS) snapshot for all active monitors (replaces the old per-monitor
// RefreshPeriodMsAt call that queried the kernel N times per DXGI enumeration). Captures exact vSyncFreq refresh
// period, VidPn AdapterLuid/SourceId/TargetId (for deterministic 25H2 routing), wire bits-per-color, and SDR white level.
static std::vector<DisplayConfigPathMeta> QueryDisplayConfigSnapshot(bool queryColorInfo = true)
{
    std::vector<DisplayConfigPathMeta> out;
    UINT32 nPaths = 0, nModes = 0;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &nPaths, &nModes) != ERROR_SUCCESS || nPaths == 0)
        return out;
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(nPaths);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(nModes);
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &nPaths, paths.data(), &nModes, modes.data(), nullptr) != ERROR_SUCCESS)
        return out;
    out.reserve(nPaths);
    for (UINT32 i = 0; i < nPaths; i++) {
        const auto& path = paths[i];
        const UINT32 si = path.sourceInfo.modeInfoIdx, ti = path.targetInfo.modeInfoIdx;
        if (si >= nModes || ti >= nModes) continue;
        if (modes[si].infoType != DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE ||
            modes[ti].infoType != DISPLAYCONFIG_MODE_INFO_TYPE_TARGET) continue;
        DisplayConfigPathMeta m;
        m.left = modes[si].sourceMode.position.x;
        m.top = modes[si].sourceMode.position.y;
        m.adapterLuidLow = static_cast<uint32_t>(path.sourceInfo.adapterId.LowPart);
        m.adapterLuidHigh = static_cast<int32_t>(path.sourceInfo.adapterId.HighPart);
        m.vidPnSourceId = path.sourceInfo.id;
        m.vidPnTargetId = path.targetInfo.id;
        const DISPLAYCONFIG_RATIONAL v = modes[ti].targetMode.targetVideoSignalInfo.vSyncFreq;
        if (v.Numerator != 0 && v.Denominator != 0)
            m.refreshMs = static_cast<float>(1000.0 * v.Denominator / v.Numerator);

        if (queryColorInfo) {
            DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO aci = {};
            aci.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO;
            aci.header.size = sizeof(aci);
            aci.header.adapterId = path.targetInfo.adapterId;
            aci.header.id = path.targetInfo.id;
            if (DisplayConfigGetDeviceInfo(&aci.header) == ERROR_SUCCESS && aci.bitsPerColorChannel > 0)
                m.linkBpc = aci.bitsPerColorChannel;

            DISPLAYCONFIG_SDR_WHITE_LEVEL swl = {};
            swl.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL;
            swl.header.size = sizeof(swl);
            swl.header.adapterId = path.targetInfo.adapterId;
            swl.header.id = path.targetInfo.id;
            if (DisplayConfigGetDeviceInfo(&swl.header) == ERROR_SUCCESS && swl.SDRWhiteLevel > 0)
                m.sdrWhiteNits = static_cast<float>(swl.SDRWhiteLevel) * 80.0f / 1000.0f;

            // ACM ("Automatically manage color for apps") stays G22_P709 in DXGI on Win11 24H2/25H2;
            // DisplayConfig (GET_ADVANCED_COLOR_INFO_2 activeColorMode==1, fallback advancedColorEnabled) is authoritative.
            DisplayInfo di = {};
            di.adapterId = path.targetInfo.adapterId;
            di.targetId = path.targetInfo.id;
            const DisplayColorModeResult cm = QueryDisplayColorMode(di, /*dxgiHdrActive=*/false, /*dxgiFp16Sdr=*/false);
            m.acmSdr = (cm.mode == DisplayColorMode::AcmSdr);
        }

        out.push_back(m);
    }
    return out;
}

// One-shot DXGI enumeration — creates a fresh factory and walks adapters+outputs, joined with ONE DisplayConfig pass.
// Separated from EnumerateDxgiMonitors so the caching layer can retry on transients.
static std::vector<DxgiMonInfo> DoDxgiEnumerateOnce()
{
    std::vector<DxgiMonInfo> result;
    const std::vector<DisplayConfigPathMeta> dcSnap = QueryDisplayConfigSnapshot();
    IDXGIFactory1* factory = nullptr;
    if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory)))) {
        IDXGIAdapter1* adapter = nullptr;
        for (UINT ai = 0; factory->EnumAdapters1(ai, &adapter) == S_OK; ai++) {
            DXGI_ADAPTER_DESC1 adesc = {};
            const bool haveAdapterDesc = SUCCEEDED(adapter->GetDesc1(&adesc));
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
                        mi.linkBpc = static_cast<uint32_t>(desc1.BitsPerColor);
                        mi.hdr = (desc1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
                        mi.acmSdr = (desc1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709);
                        mi.rotation = static_cast<int>(desc1.Rotation);
                        // Join with single DisplayConfig snapshot by (left, top), preferring matching adapter LUID.
                        const DisplayConfigPathMeta* best = nullptr;
                        for (const auto& dc : dcSnap) {
                            if (dc.left != mi.left || dc.top != mi.top) continue;
                            if (!best || (haveAdapterDesc &&
                                          dc.adapterLuidLow == static_cast<uint32_t>(adesc.AdapterLuid.LowPart) &&
                                          dc.adapterLuidHigh == static_cast<int32_t>(adesc.AdapterLuid.HighPart))) {
                                best = &dc;
                            }
                        }
                        if (best) {
                            mi.refreshMs = best->refreshMs;
                            mi.adapterLuidLow = best->adapterLuidLow;
                            mi.adapterLuidHigh = best->adapterLuidHigh;
                            mi.vidPnSourceId = best->vidPnSourceId;
                            mi.vidPnTargetId = best->vidPnTargetId;
                            mi.identityValid = (best->adapterLuidLow != 0 || best->adapterLuidHigh != 0);
                            if (best->linkBpc > 0) mi.linkBpc = best->linkBpc;
                            mi.sdrWhiteNits = best->sdrWhiteNits;
                            if (!mi.hdr && best->acmSdr) mi.acmSdr = true;
                        }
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
    bool anyFp16 = false, anyHdr = false;
    for (const auto& m : g_cachedDxgiMons) {
        if (m.hdr || m.acmSdr) anyFp16 = true;
        if (m.hdr) anyHdr = true;
    }
    g_anyDxgiMonitorFp16.store(anyFp16, std::memory_order_release);
    g_anyDxgiMonitorHdr.store(anyHdr, std::memory_order_release);
    g_anyDxgiMonitorFp16Known.store(true, std::memory_order_release);
    return g_cachedDxgiMons;
}

// Lock-free one-shot DXGI color-space probe so callers holding g_monitorSettingsMutex never take g_dwmInjectMutex.
// Fills both answers (any FP16 display, any HDR display) and marks them known.
static void ProbeDxgiMonitorModesLockFree()
{
    bool anyFp16 = false, anyHdr = false;
    IDXGIFactory6* factory = nullptr;
    if (SUCCEEDED(CreateDXGIFactory1(__uuidof(IDXGIFactory6), reinterpret_cast<void**>(&factory))) && factory) {
        IDXGIAdapter1* adapter = nullptr;
        for (UINT a = 0; !anyHdr && factory->EnumAdapters1(a, &adapter) != DXGI_ERROR_NOT_FOUND; a++) {
            IDXGIOutput* output = nullptr;
            for (UINT o = 0; !anyHdr && adapter->EnumOutputs(o, &output) != DXGI_ERROR_NOT_FOUND; o++) {
                IDXGIOutput6* output6 = nullptr;
                if (SUCCEEDED(output->QueryInterface(__uuidof(IDXGIOutput6), reinterpret_cast<void**>(&output6))) && output6) {
                    DXGI_OUTPUT_DESC1 d1 = {};
                    if (SUCCEEDED(output6->GetDesc1(&d1)) && d1.AttachedToDesktop) {
                        if (d1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020) {
                            anyFp16 = true;
                            anyHdr = true;   // (an HDR display answers both: the scan may stop)
                        } else if (d1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709) {
                            anyFp16 = true;
                        }
                    }
                    output6->Release();
                }
                output->Release();
            }
            adapter->Release();
        }
        factory->Release();
    }
    // ACM SDR ("Automatically manage color for apps") stays G22_P709 in DXGI on Windows 11 24H2 / 25H2: the colour
    // space above never says it. DisplayConfig is authoritative, exactly as in the cached enumeration
    // (DoDxgiEnumerateOnce joins the same snapshot) — without it this probe answered "no FP16 display" on an ACM-only
    // desktop until the first full enumeration, and the deband module (FP16 only) was not counted as hook work.
    // Only asked when DXGI found none (an HDR display already answers both). No lock: DisplayConfig queries alone.
    if (!anyFp16) {
        for (const DisplayConfigPathMeta& p : QueryDisplayConfigSnapshot(/*queryColorInfo=*/true)) {
            if (p.acmSdr) { anyFp16 = true; break; }
        }
    }
    g_anyDxgiMonitorFp16.store(anyFp16, std::memory_order_release);
    g_anyDxgiMonitorHdr.store(anyHdr, std::memory_order_release);
    g_anyDxgiMonitorFp16Known.store(true, std::memory_order_release);
}

bool AnyDxgiMonitorFp16()
{
    if (!g_anyDxgiMonitorFp16Known.load(std::memory_order_acquire)) ProbeDxgiMonitorModesLockFree();
    return g_anyDxgiMonitorFp16.load(std::memory_order_acquire);
}

bool AnyDxgiMonitorHdr()
{
    if (!g_anyDxgiMonitorFp16Known.load(std::memory_order_acquire)) ProbeDxgiMonitorModesLockFree();
    return g_anyDxgiMonitorHdr.load(std::memory_order_acquire);
}

// ---------------------------------------------------------------------------
// CP4 live SDR gamma 2.2: what the shared config and the MHC plan read (the machine itself is further down)
// ---------------------------------------------------------------------------
// Written by the GUI thread's tick (TickCp4LiveStateMachine) and by the config publish; read lock-free from any thread.
static std::atomic<uint8_t> g_cp4State{ static_cast<uint8_t>(Cp4LiveState::Off) };
static std::atomic<bool> g_cp4LiveGate{ false };      // true: the hook flag follows g_cp4PublishHook, not the switch
static std::atomic<bool> g_cp4PublishHook{ false };
static std::atomic<bool> g_cp4HoldMhcDg{ false };
// What the DLL can be expected to do before it has said so: -1 = nothing staged yet in this process (assumed live:
// the MHC variants then step aside before the first attach, and come straight back if the DLL turns out passive),
// 0 = the last staged resolution.dat lacked the live-eviction symbols, or a DLL stayed silent; 1 = it had them.
static std::atomic<int> g_cp4Predicted{ -1 };
static std::atomic<bool> g_cp4AcmGuard{ false };
static std::atomic<uint32_t> g_cp4AcmGuardKeepDgMask{ 0 };
static std::atomic<bool> g_cp4TickPosted{ false };
static std::atomic<uint32_t> g_cp4AttachEpoch{ 0 };
// This process's successful injections (DwmHookInjectSerial): one resident DLL told from the next.
static std::atomic<uint32_t> g_hookInjectSerial{ 0 };

// The user's pause of per-surface SDR gamma 2.2 (the hotkey / the DESKTOP GAMMA switch), while the feature is what
// they run: hook mode and the switch. Nothing applies gamma to SDR content then, by their choice — the HDR MHC
// variants keep desktop gamma out (gui_mhc.cpp SdrGammaKeepsMhcDgOut) and so does the overlay's shader
// (IsDwmSdrGammaSplicedCached). Atomics only.
static bool Cp4UserPausedNow() {
    return g_sdrGammaHotkeyPaused.load(std::memory_order_acquire) && g_dwmHookMode.load() && g_dwmHookSdrGamma22.load();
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
static std::atomic<bool> g_hookOwnedByOtherSession{ false };
bool DwmHookOwnedByOtherSession() { return g_hookOwnedByOtherSession.load(); }
static std::atomic<bool> g_hookLivePreflightFailed{ false };
bool DwmHookLivePreflightFailed() { return g_hookLivePreflightFailed.load(); }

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
    std::lock_guard<std::recursive_mutex> lock(g_dwmInjectMutex);
    g_injectedSetValid = false;   // whatever happens below, the old set no longer describes the hook
    g_hookStagingRefused = false;
    g_hookOwnedByOtherSession = false;
    g_hookLivePreflightFailed = false;

    // Claim machine-wide ownership so another logged-in session running DesktopLUT cannot collide on
    // Global\DesktopLUT_DwmHook_Config or mutually eject our hook. Released on early failure if not resident.
    if (!AcquireDwmHookOwnership()) {
        g_hookOwnedByOtherSession = true;
        std::wcerr << L"[DWM Hook] Another DesktopLUT session currently owns the DWM hook — not injecting" << std::endl;
        return L"Another DesktopLUT session on this machine currently owns the DWM hook.";
    }
    struct OwnershipGuard {
        bool releaseOnExit = true;
        ~OwnershipGuard() {
            if (releaseOnExit && !g_hookDllLoadedByUs.load())
                ReleaseDwmHookOwnership();
        }
    } ownerGuard;

    SystemImpersonationGuard impGuard;

    // --- Acquire dwm.exe access (thread-scoped SeDebugPrivilege direct first; non-PPL SYSTEM fallback) ---
    std::wstring err = AcquireDwmAccess(impGuard);
    if (!err.empty()) {
        std::wcout << L"[DWM Hook] dwm.exe access FAILED: " << err << std::endl;
        return err;
    }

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
                } else {
                    std::wcerr << L"[DWM Hook] Could not open dwm.exe PID " << pid
                               << L" to unload stale DLL: " << GetLastErrorString() << std::endl;
                    stillLoaded = true;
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
        // No DLL of ours is resident now: if a later staging/injection step fails, OwnershipGuard releases ownership.
        g_hookDllLoadedByUs.store(false);
    }

    // No DLL of ours is resident from here on: the FALD governors' status & telemetry blocks start empty.
    ResetDwmHookFaldStatus();
    ResetDwmHookTelemetry();

    // From here to the remote LoadLibraryW this thread works as ITSELF (the elevated administrator), not as SYSTEM:
    // the hook folder is created with Administrators as its owner and nothing in it needs more (see AcquireDwmAccess).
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
    ResetHookLiveLuts();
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
                held.baseInfo = ParseHookFaldPanelInfo(staged.data(), staged.size());
                held.heldInfo = held.baseInfo;
                held.sentInfo = held.baseInfo;
                held.infoEpoch = ++g_faldPanelInfoEpoch;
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
            char line[192];
            if (mi.identityValid) {
                snprintf(line, sizeof(line), "%d %d %d %d %d %d %u %d %u %u\n",
                         mi.left, mi.top, mi.w, mi.h, mi.bpc, hdr,
                         mi.adapterLuidLow, mi.adapterLuidHigh, mi.vidPnSourceId, mi.vidPnTargetId);
            } else {
                snprintf(line, sizeof(line), "%d %d %d %d %d %d\n", mi.left, mi.top, mi.w, mi.h, mi.bpc, hdr);
            }
            text += line;
            std::wcout << L"[DWM Hook] DXGI monitor: (" << mi.left << L"," << mi.top
                       << L") " << mi.w << L"x" << mi.h << L" bpc=" << mi.bpc
                       << L" hdr=" << hdr;
            if (mi.identityValid)
                std::wcout << L" VidPn=(" << mi.adapterLuidLow << L":" << mi.vidPnSourceId << L"/" << mi.vidPnTargetId << L")";
            std::wcout << std::endl;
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

    // --- Acquire dwm.exe access again only to open dwm.exe and create its threads ---
    err = AcquireDwmAccess(impGuard);
    if (!err.empty()) {
        std::wcout << L"[DWM Hook] dwm.exe access FAILED: " << err << std::endl;
        return err;
    }

    bool anyFailed = false;
    int injectedCount = 0;
    bool stagedResolution = false;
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

        // Live-memory pre-flight against the dwmcore.dll actually mapped into this dwm.exe
        // (authoritative over on-disk dwmcore.dll during pending-reboot OS updates, and catches live hooks/patches
        // installed by other programs such as Windhawk mods or another dwm_lut).
        {
            const DwmHookPreflight livePf = DwmHookPreflightForProcess(hProcess);
            if (!livePf.ok) {
                g_hookLivePreflightFailed = true;
                std::wcerr << L"[DWM Hook] Live-process pre-flight failed for dwm.exe PID " << pid
                           << L" — refusing to inject" << std::endl;
                CloseHandle(hProcess);
                anyFailed = true;
                if (firstError.empty()) {
                    firstError = DwmHookPreflightReason(livePf);
                    if (DwmHookPreflightCheck().ok) {
                        firstError += L"\n\nThe on-disk dwmcore.dll matches, so the live dwm.exe image may already be "
                                      L"patched by another program (e.g. a Windhawk mod or another DWM hook) or waiting "
                                      L"for a reboot after a Windows update.";
                    }
                }
                continue;
            }
        }

        // Stage luts\resolution.dat once (when Selective iFlip is enabled, or SDR gamma 2.2 through the hook is asked
        // for or still spliced in this dwm.exe: CP4's live eviction reads its symbols and offsets there) from this
        // live dwm.exe's mapped dwmcore.dll (falling back to System32\dwmcore.dll) so DwmHook.dll gets GUID-verified
        // vtable/symbol RVAs.
        // Never invoke Tier 2 dbghelp.dll while impersonating SYSTEM: the symbol cache is empty (Tier 2 off) only
        // when the thread wears a SYSTEM token (impGuard.isSystemToken, the fallback path). The usual token is this
        // process's own with SeDebugPrivilege (impGuard.active alone), under which the local PDB cache
        // (<hook folder>\symbols) resolves as on any elevated run — gating on `active` switched Tier 2 off for every
        // injection, since every injection impersonates.
        const bool sdrGammaResolution = g_dwmHookSdrGamma22.load() || IsDwmSdrGammaSplicedForCurrentDwm();
        if (!stagedResolution && (g_dwmHookSelectiveIFlip.load() || sdrGammaResolution)) {
            bool cp4LiveStaged = false;   // what the DLL will be able to do with what it is handed
            DwmcoreImage resImg;
            if (!LoadDwmcoreImageFromProcess(hProcess, resImg)) {
                wchar_t sysDir[MAX_PATH] = {};
                if (GetSystemDirectoryW(sysDir, MAX_PATH) > 0)
                    LoadDwmcoreImage(std::wstring(sysDir) + L"\\dwmcore.dll", resImg);
            }
            if (resImg.valid && resImg.hasCodeView) {
                const std::wstring symCache = impGuard.isSystemToken ? std::wstring() : (layout.root + L"\\symbols");
                const DwmHookResolution res = ResolveDwmcoreSymbols(resImg, DwmHookBuildCheck().osBuild, symCache);
                // 2048: the CP4 `sym` / `off` lines (21 of them, each written only when resolved) come after the eight
                // the selective-iFlip set always writes; 1024 could cut the manifest short of them.
                char resBuf[2048] = {};
                const size_t resLen = DwmHookSerializeResolution(res, resBuf, sizeof(resBuf));
                if (resLen > 0) {
                    if (WriteNewChildAt(luts.get(), DWM_HOOK_RESOLUTION_FILE_W, resBuf, resLen) == 0) {
                        stagedResolution = true;
                        cp4LiveStaged = DwmHookResolutionHasCp4LiveEvict(res);
                        std::wcout << L"[DWM Hook] Staged resolution.dat (tier=" << res.tier
                                   << L", ddisplay_vt=0x" << std::hex << res.ddisplaySwapChainVtableRva
                                   << L", legacy_vt=0x" << res.legacySwapChainVtableRva << std::dec
                                   << L", SDR gamma live eviction " << (cp4LiveStaged ? L"resolved" : L"not resolved")
                                   << L")" << std::endl;
                    }
                }
            }
            // The live machine's expectation until the DLL reports its capability (PlanCp4LiveStep predictedLive).
            if (sdrGammaResolution) g_cp4Predicted.store(cp4LiveStaged ? 1 : 0, std::memory_order_release);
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

    // Injection succeeded — keep the staged DLL (dwm.exe has it loaded) and machine ownership
    dllGuard.active = false;
    ownerGuard.releaseOnExit = false;
    std::wcout << L"[DWM Hook] Injection successful" << std::endl;
    g_injectedSet = monitors;
    g_injectedSetValid = true;
    g_hookInjectSerial.fetch_add(1, std::memory_order_acq_rel);   // a new resident DLL (DwmHookInjectSerial)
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

    // Do not sabotage a live hook actively owned by another elevated DesktopLUT session.
    if (!AcquireDwmHookOwnership()) {
        std::wcerr << L"[DWM Hook] Another DesktopLUT session owns the DWM hook — skipping uninject" << std::endl;
        g_hookDllLoadedByUs.store(false);
        return {};
    }

    std::wcout << L"[DWM Hook] Uninjecting..." << std::endl;

    // Acquire access to dwm.exe — SeDebugPrivilege direct first, non-PPL SYSTEM fallback
    std::wstring elevErr = AcquireDwmAccess(impGuard);
    if (!elevErr.empty()) {
        std::wcout << L"[DWM Hook] dwm.exe access failed for uninjection: " << elevErr << std::endl;
        if (!g_hookDllLoadedByUs.load()) ReleaseDwmHookOwnership();
        return elevErr;
    }

    auto dwmPids = FindProcessesByName(L"dwm.exe");
    if (dwmPids.empty()) {
        std::wcout << L"[DWM Hook] No dwm.exe processes found" << std::endl;
        g_hookDllLoadedByUs.store(false);
        CloseDwmHookSharedMemory();
        impGuard.disengage();
        ReleaseDwmHookOwnership();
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
            anyStillLoaded = true;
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
    if (!anyStillLoaded) {
        DeleteStagedHookDll();
        ReleaseDwmHookOwnership();
    }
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
// kicking. Without Selective iFlip nothing is in independent flip in hook mode (DisableIndependentFlip), so no VRR
// path is disturbed. WITH Selective iFlip a whitelisted game owns its monitor in independent flip (VRR passthrough,
// DWM_HOOK_POLICY_VRR_PASSTHROUGH): a topmost layered window over it, even 1 x 1 px, pulls the game back into
// composition and drops G-Sync. That monitor is therefore excluded for as long as it is in passthrough: never shown,
// never kicked, hidden at once (FaldKickDecide), and it does not count towards wanting the thread at all
// (DwmHookConfigWantsFaldKicker). The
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
    bool vrr = false;        // this tick: in VRR passthrough under Selective iFlip (excluded)
    bool settling = false;   // this tick: SETTLE fired within FALD_KICK_QUIET_MS (never while `vrr`)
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

bool DwmHookConfigWantsFaldKicker(const DwmHookSharedConfigV2& v2)
{
    const DwmHookSharedConfig& cfg = v2.ex.head;
    const uint32_t n = cfg.numMonitors < MAX_DWM_HOOK_MONITORS ? cfg.numMonitors : MAX_DWM_HOOK_MONITORS;
    for (uint32_t i = 0; i < n; i++) {
        if (!DwmHookFaldEnabled(cfg.faldFlags[i])) continue;
        if (v2.ext.mon[i].policyFlags & DWM_HOOK_POLICY_VRR_PASSTHROUGH) continue;   // the game owns it: no kick window
        return true;
    }
    return false;
}

bool DwmHookConfigWantsFaldKicker(const DwmHookSharedConfig& cfg)
{
    const uint32_t n = cfg.numMonitors < MAX_DWM_HOOK_MONITORS ? cfg.numMonitors : MAX_DWM_HOOK_MONITORS;
    for (uint32_t i = 0; i < n; i++)
        if (DwmHookFaldEnabled(cfg.faldFlags[i])) return true;
    return false;
}

FaldKickDecision FaldKickDecide(bool settling, bool contentArrived, bool vrrPassthrough, bool currentlyShown)
{
    FaldKickDecision d;
    if (vrrPassthrough) {              // excluded: off the screen now, whatever the settle state says
        d.wantHide = currentlyShown;
        return d;
    }
    if (settling && !contentArrived) { // DWM would present nothing on this monitor: dirty the kick pixel
        d.wantKick = true;
        d.wantShow = !currentlyShown;
        return d;
    }
    // settling with content: DWM composes anyway, the window stays as it is. Not settling: the session is over.
    d.wantHide = !settling && currentlyShown;
    return d;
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
        const std::vector<DisplayConfigPathMeta> dcSnap = QueryDisplayConfigSnapshot(/*queryColorInfo=*/false);
        double fastest = 0.0;                                          // the pacing period follows refresh changes
        for (const FaldKickMonitor& m : mons) {
            float ms = 0.0f;
            for (const auto& dc : dcSnap) {
                if (dc.left == (int)m.origin.x && dc.top == (int)m.origin.y && dc.refreshMs > 1.0f) {
                    ms = dc.refreshMs;
                    break;
                }
            }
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
    // Selective iFlip as the attached DLL has it (IsDwmHookSelectiveIFlipExpected), not the switch alone: with the
    // switch on but the DLL's hooks missing, a "passthrough" monitor is still composed and shaded by the hook, and its
    // LED-lag settle needs the kicks like any other. Re-read at most twice a second while this thread ticks (an event
    // open and a status copy; two atomics with the switch off): it moves only when a DLL attaches or leaves, and with
    // no DLL attached, or one that has not reported yet, the answer is the switch — which keeps the kick window off
    // a game's monitor.
    bool selectiveIFlip = false;
    ULONGLONG selectiveIFlipReadMs = 0;
    for (;;) {
        // The ONE clock read of this tick: parking, the list refresh, every monitor's "settling" and the idle decision
        // all use it. (The kick pass used to read the clock again after its wait: GetTickCount64 steps by up to 15.6 ms,
        // so that pass could still see a monitor inside the quiet window and leave its window shown while the next
        // loop head, one step later, saw nobody settling and went to the idle wait — a topmost window left on screen
        // until the next settle.)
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

        // This tick's facts per monitor, all against `now`.
        if (selectiveIFlipReadMs == 0 || now - selectiveIFlipReadMs >= 500) {
            selectiveIFlip = IsDwmHookSelectiveIFlipExpected();
            selectiveIFlipReadMs = now ? now : 1;
        }
        bool active = false;
        for (FaldKickMonitor& m : mons) {
            m.vrr = selectiveIFlip && IsMonitorVrrPassthrough((int)m.origin.x, (int)m.origin.y);
            if (m.vrr) {
                // A whitelisted game owns this monitor in independent flip: no topmost window over it, not for one
                // frame. Its settle session is dropped (the events are drained so nothing stale kicks when it leaves
                // passthrough), and the window comes off the screen now, whether or not anything else is settling.
                WaitForSingleObject(m.settle, 0);
                WaitForSingleObject(m.content, 0);
                m.lastSettleMs = 0;
                m.settling = false;
                if (FaldKickDecide(false, false, true, m.shown).wantHide) {
                    ShowWindow(m.wnd, SW_HIDE);
                    m.shown = false;
                }
                continue;
            }
            if (WaitForSingleObject(m.settle, 0) == WAIT_OBJECT_0) m.lastSettleMs = now;
            m.settling = m.lastSettleMs && (now - m.lastSettleMs < FALD_KICK_QUIET_MS);
            if (m.settling) active = true;
        }

        if (!active) {
            // idle. Every kick window comes off the screen BEFORE the wait, unconditionally: nothing settles, so
            // nothing may stay topmost for the (unbounded) time until the next settle.
            for (FaldKickMonitor& m : mons) {
                if (!m.shown) continue;
                ShowWindow(m.wnd, SW_HIDE);
                m.shown = false;
            }
            // sleep on stop / prime / wake / the SETTLE event of every monitor that may be kicked, pumping messages;
            // wake at least for the list refresh. A monitor in VRR passthrough is not waited on (its settle is
            // ignored anyway); the wake event fires when a monitor enters or leaves passthrough.
            HANDLE waits[MAXIMUM_WAIT_OBJECTS];
            size_t waitMon[MAXIMUM_WAIT_OBJECTS] = {};
            DWORD n = 0;
            waits[n++] = g_faldKickStop;
            waits[n++] = g_faldPrimeEvent;
            waits[n++] = g_faldKickWake;
            for (size_t i = 0; i < mons.size(); i++) {
                if (mons[i].vrr) continue;
                waitMon[n] = i;
                waits[n++] = mons[i].settle;
            }
            const DWORD w = MsgWaitForMultipleObjectsEx(n, waits, (DWORD)FALD_KICK_ENUM_MS, QS_ALLINPUT, MWMO_INPUTAVAILABLE);
            if (w == WAIT_OBJECT_0) break;                                   // stop
            if (w == WAIT_OBJECT_0 + 1) handlePrime();
            else if (w >= WAIT_OBJECT_0 + 3 && w < WAIT_OBJECT_0 + n) mons[waitMon[w - WAIT_OBJECT_0]].lastSettleMs = GetTickCount64();
            else if (w == WAIT_FAILED) Sleep(50);
            PumpThreadMessages();
            continue;
        }

        // kicking: one pass per composition, decided on this tick's facts
        if (WaitForSingleObject(g_faldPrimeEvent, 0) == WAIT_OBJECT_0) handlePrime();
        alpha = (BYTE)(3 - alpha);                                           // 1 <-> 2: a change DWM has to compose
        for (FaldKickMonitor& m : mons) {
            if (m.vrr) continue;                                             // handled (hidden, drained) above
            const bool contentArrived = (WaitForSingleObject(m.content, 0) == WAIT_OBJECT_0);
            const FaldKickDecision d = FaldKickDecide(m.settling, contentArrived, false, m.shown);
            if (d.wantKick) {
                FaldKickPaint(m.wnd, m.origin, alpha, screenDC, memDC, (DWORD*)bits);
                if (d.wantShow) {
                    SetWindowPos(m.wnd, HWND_TOPMOST, m.origin.x, m.origin.y, 1, 1, SWP_NOACTIVATE | SWP_SHOWWINDOW);
                    m.shown = true;
                }
            } else if (d.wantHide) {
                ShowWindow(m.wnd, SW_HIDE);
                m.shown = false;
            }
        }
        PumpThreadMessages();

        // then one refresh of the fastest monitor (timer), or at once on stop; the next tick reads the clock again
        if (paceTimer) {
            LARGE_INTEGER due; due.QuadPart = -(LONGLONG)(pacePeriodMs * 10000.0);   // relative, 100 ns units
            SetWaitableTimer(paceTimer, &due, 0, nullptr, nullptr, FALSE);
            HANDLE w2[2] = { g_faldKickStop, paceTimer };
            WaitForMultipleObjects(2, w2, FALSE, 100);
        } else {
            WaitForSingleObject(g_faldKickStop, (DWORD)(pacePeriodMs + 0.5));
        }
        if (WaitForSingleObject(g_faldKickStop, 0) == WAIT_OBJECT_0) break;  // stop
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

// Positive per-monitor telemetry block (dwm_hook_config.h DwmHookTelemetryBlock): created once and kept
// mapped for the life of the process (like g_faldStatusPtr) so readers (ETW monitor, state.get) need no lock.
static std::atomic<DwmHookTelemetryBlock*> g_telemetryPtr{ nullptr };
// The same view at its full V2 size (the CP4 status tail after the v1 block); null when only the v1 size could be
// mapped (EnsureDwmHookTelemetry).
static std::atomic<DwmHookTelemetryBlockV2*> g_telemetryV2Ptr{ nullptr };
static HANDLE g_telemetryHandle = nullptr;
// The splice latch: the pid of the dwm.exe this process last saw spliced. It counts ONLY for that pid
// (IsDwmSdrGammaSplicedForCurrentDwm compares it with the session's current dwm.exe): a dwm.exe restart (crash,
// sign-out) starts with a stock shader cache (new PID drops the latch), while a same-PID device reset
// (Win+Ctrl+Shift+B / TDR) resets the manual-reset kernel marker when DwmHook.dll observes the fresh stock device.
static std::atomic<DWORD> g_sdrGammaSplicedDwmPid{ 0 };
// Lock-free cached verdict published for the overlay render thread (M3: zero syscalls / snapshots on present path).
static std::atomic<bool> g_cachedSdrGammaSpliced{ false };
// Test-only override (SetDwmSdrGammaSplicedLatchForTest): nonzero = "spliced" whatever dwm.exe runs. Kept apart from
// the pid-scoped latch so the tests' made-up pid (4321) keeps working without weakening the production rule.
static std::atomic<uint32_t> g_sdrGammaSplicedTestLatch{ 0 };
static std::atomic<DWORD> g_cachedSessionDwmPid{ 0 };
static std::atomic<ULONGLONG> g_cachedSessionDwmPidTick{ 0 };

static DWORD FindCurrentSessionDwmPid() {
    DWORD ownSession = 0;
    const bool haveOwnSession = (ProcessIdToSessionId(GetCurrentProcessId(), &ownSession) != FALSE);

    // WTSEnumerateProcessesW yields SessionId + ProcessId without opening dwm.exe (ProcessIdToSessionId(dwmPid)
    // fails with ERROR_ACCESS_DENIED on Win11 without SeDebugPrivilege because dwm.exe runs as Window Manager\DWM-n).
    if (haveOwnSession) {
        PWTS_PROCESS_INFOW procs = nullptr;
        DWORD count = 0;
        if (WTSEnumerateProcessesW(WTS_CURRENT_SERVER_HANDLE, 0, 1, &procs, &count) && procs) {
            DWORD found = 0;
            for (DWORD i = 0; i < count; i++) {
                if (procs[i].SessionId == ownSession && procs[i].pProcessName &&
                    _wcsicmp(procs[i].pProcessName, L"dwm.exe") == 0) {
                    found = procs[i].ProcessId;
                    break;
                }
            }
            WTSFreeMemory(procs);
            if (found != 0) return found;
        }
    }

    const auto pids = FindProcessesByName(L"dwm.exe");
    if (haveOwnSession) {
        for (DWORD pid : pids) {
            DWORD s = 0;
            if (ProcessIdToSessionId(pid, &s) && s == ownSession) return pid;
        }
    }
    return (pids.size() == 1) ? pids[0] : 0;
}

static DWORD CurrentSessionDwmPidCached() {
    const ULONGLONG now = GetTickCount64();
    const ULONGLONG prevTick = g_cachedSessionDwmPidTick.load(std::memory_order_acquire);
    const DWORD cached = g_cachedSessionDwmPid.load(std::memory_order_acquire);
    if (cached != 0 && prevTick != 0 && (now - prevTick) < 2000ull)
        return cached;

    const DWORD found = FindCurrentSessionDwmPid();
    g_cachedSessionDwmPid.store(found, std::memory_order_release);
    g_cachedSessionDwmPidTick.store(now, std::memory_order_release);
    return found;
}

// A named event the DLL made, read by the host: `*outTrustedExists` = it exists and its owner is SYSTEM, Administrators
// or a Window Manager account (an event of that name anybody else created says nothing); the return value = it is
// also signalled now. A zero-timeout wait: the splice marker is manual-reset, so reading it does not consume it.
static bool QueryDllEventSignaledTrusted(const wchar_t* name, bool* outTrustedExists)
{
    if (outTrustedExists) *outTrustedExists = false;
    HANDLE h = OpenEventW(SYNCHRONIZE | READ_CONTROL, FALSE, name);
    if (!h) return false;
    bool signaled = false;
    if (DwmHookHandleOwnerTrusted(h)) {
        if (outTrustedExists) *outTrustedExists = true;
        signaled = (WaitForSingleObject(h, 0) == WAIT_OBJECT_0);
    }
    CloseHandle(h);
    return signaled;
}

bool IsDwmSdrGammaSplicedForCurrentDwm() {
    auto publish = [](bool v) {
        // The cached verdict is what the overlay's desktop gamma steps aside for: the live machine's hold counts there
        // exactly as it does for the MHC variants (Cp4HoldsMhcDesktopGamma). The return value stays the raw evidence.
        g_cachedSdrGammaSpliced.store(v || g_cp4HoldMhcDg.load(std::memory_order_acquire), std::memory_order_release);
        return v;
    };
    if (g_sdrGammaSplicedTestLatch.load(std::memory_order_acquire) != 0) return publish(true);   // tests only

    // Everything below is about THIS session's running dwm.exe; evidence about any other pid is not evidence.
    const DWORD curPid = CurrentSessionDwmPidCached();
    if (curPid == 0) return publish(false);   // no dwm.exe to have spliced anything (the latch is left for when one answers)

    // 1. The kernel marker DwmHook.dll keeps inside dwm.exe (a manual-reset event, its handle never closed there, so
    //    it survives the DLL's unload and goes with the dwm.exe): SIGNALED = spliced; RESET = the DLL reverted the
    //    splice cleanly on a fresh stock device — authoritative even if stale telemetry still held an old count.
    wchar_t evName[96];
    DwmHookSdrGammaSplicedEventName(curPid, evName, _countof(evName));
    bool trustedExists = false;
    const bool signaled = QueryDllEventSignaledTrusted(evName, &trustedExists);
    if (trustedExists) {
        g_sdrGammaSplicedDwmPid.store(signaled ? curPid : 0, std::memory_order_release);
        return publish(signaled);
    }

    // 2. Fallback when the event has not been created yet (or cannot be opened): telemetry for THIS dwm.exe PID.
    DwmHookTelemetryBlock* b = g_telemetryPtr.load(std::memory_order_acquire);
    if (b && b->magic == DWM_HOOK_TELEMETRY_MAGIC && b->version == DWM_HOOK_TELEMETRY_VERSION &&
        b->dwmPid == curPid && b->sdrGammaSpliceCount > 0u) {
        g_sdrGammaSplicedDwmPid.store(curPid, std::memory_order_release);
        return publish(true);
    }

    // 3. No marker and no live telemetry splice: the latch, for this pid only. One left by a dwm.exe that is gone is dropped.
    DWORD latched = g_sdrGammaSplicedDwmPid.load(std::memory_order_acquire);
    if (latched != 0 && latched != curPid) {
        g_sdrGammaSplicedDwmPid.compare_exchange_strong(latched, 0, std::memory_order_acq_rel);
        return publish(false);
    }
    return publish(latched == curPid);
}

bool IsDwmSdrGammaSplicedCached() {
    // What the overlay's desktop gamma steps aside for: the splice (or the live machine's hold), and the user's pause
    // of per-surface 2.2 — the pause means "no gamma on SDR content", for the overlay's shader exactly as for the HDR
    // MHC variants (the pause used to clear g_desktopGammaMode for this; it no longer touches the configured mode).
    return g_cachedSdrGammaSpliced.load(std::memory_order_acquire) || Cp4UserPausedNow();
}

void SetDwmSdrGammaSplicedLatchForTest(uint32_t dwmPid) {
    g_sdrGammaSplicedTestLatch.store(dwmPid, std::memory_order_release);
    if (dwmPid == 0) g_sdrGammaSplicedDwmPid.store(0, std::memory_order_release);   // "not spliced" for the tests
    g_cachedSdrGammaSpliced.store(dwmPid != 0, std::memory_order_release);
}

static DwmHookTelemetryBlock* EnsureDwmHookTelemetry() {   // g_dwmInjectMutex held
    DwmHookTelemetryBlock* b = g_telemetryPtr.load();
    if (b) return b;
    // The section is made at the V2 size (the v1 block + the CP4 status tail). A DLL that predates the tail maps the
    // first sizeof(DwmHookTelemetryBlock) bytes, whose layout is unchanged, and never sees it.
    g_telemetryHandle = CreateHookObject(DwmHookObjectKind::SectionShared, L"DWM hook telemetry block", [](SECURITY_ATTRIBUTES* sa) {
        return CreateFileMappingW(INVALID_HANDLE_VALUE, sa, PAGE_READWRITE, 0, sizeof(DwmHookTelemetryBlockV2),
                                  DWM_HOOK_TELEMETRY_NAME);
    });
    if (!g_telemetryHandle) return nullptr;
    DwmHookTelemetryBlockV2* v2 = static_cast<DwmHookTelemetryBlockV2*>(
        MapViewOfFile(g_telemetryHandle, FILE_MAP_WRITE, 0, 0, sizeof(DwmHookTelemetryBlockV2)));
    if (v2) {
        b = &v2->base;   // offset 0: the v1 readers below keep their pointer
    } else {
        // A section of this name an older DesktopLUT made at the v1 size (a DLL of its still holds it open): the v1
        // block alone. No status tail then: the live machine reads "not reported" and stays passive.
        b = static_cast<DwmHookTelemetryBlock*>(MapViewOfFile(g_telemetryHandle, FILE_MAP_WRITE, 0, 0, sizeof(DwmHookTelemetryBlock)));
    }
    if (!b) { CloseHandle(g_telemetryHandle); g_telemetryHandle = nullptr; return nullptr; }
    g_telemetryV2Ptr.store(v2);
    g_telemetryPtr.store(b);
    return b;
}

void ResetDwmHookTelemetry() {
    std::lock_guard<std::recursive_mutex> lock(g_dwmInjectMutex);
    DwmHookTelemetryBlock* b = EnsureDwmHookTelemetry();
    if (!b) return;
    if (DwmHookTelemetryBlockV2* v2 = g_telemetryV2Ptr.load()) memset(v2, 0, sizeof(DwmHookTelemetryBlockV2));
    else memset(b, 0, sizeof(DwmHookTelemetryBlock));
}

bool ReadDwmHookSdrGammaStatus(DwmHookSdrGammaStatus& out) {
    std::memset(&out, 0, sizeof(out));
    DwmHookTelemetryBlockV2* v2 = g_telemetryV2Ptr.load(std::memory_order_acquire);
    if (!v2) return false;
    const DwmHookSdrGammaStatus* s = &v2->sdrGamma;
    for (int attempt = 0; attempt < 3; attempt++) {
        const uint32_t s1 = s->seq;
        if (s1 & 1u) { YieldProcessor(); continue; }   // the DLL is writing
        std::atomic_thread_fence(std::memory_order_acquire);
        DwmHookSdrGammaStatus tmp;
        std::memcpy(&tmp, (const void*)s, sizeof(tmp));
        std::atomic_thread_fence(std::memory_order_acquire);
        if (s->seq != s1) continue;
        if (tmp.magic != DWM_HOOK_SDR_STATUS_MAGIC || tmp.version != DWM_HOOK_SDR_STATUS_VERSION) return false;
        out = tmp;
        return true;
    }
    return false;
}

bool ReadDwmHookTelemetry(DwmHookTelemetryBlock& out) {
    DwmHookTelemetryBlock* b = g_telemetryPtr.load();
    if (!b) return false;
    std::memset(&out, 0, sizeof(out));
    out.magic = b->magic;
    out.version = b->version;
    out.dwmPid = b->dwmPid;
    if (out.magic != DWM_HOOK_TELEMETRY_MAGIC || out.version != DWM_HOOK_TELEMETRY_VERSION)
        return false;
    uint32_t n = b->activeSlots;
    if (n > MAX_DWM_HOOK_MONITORS) n = MAX_DWM_HOOK_MONITORS;
    std::atomic_thread_fence(std::memory_order_acquire);
    out.activeSlots = n;
    for (uint32_t i = 0; i < n; i++) {
        DwmHookMonitorTelemetry tmp = {};
        bool got = false;
        for (int attempt = 0; attempt < 8; attempt++) {
            const uint32_t s1 = b->slots[i].seq;
            if (s1 & 1u) { YieldProcessor(); continue; }
            std::atomic_thread_fence(std::memory_order_acquire);
            std::memcpy(&tmp, (const void*)&b->slots[i], sizeof(tmp));
            std::atomic_thread_fence(std::memory_order_acquire);
            if (b->slots[i].seq == s1) { got = true; break; }
        }
        out.slots[i] = got ? tmp : DwmHookMonitorTelemetry{};
    }
    out.sdrGammaSpliceCount = b->sdrGammaSpliceCount;
    out.sdrGammaHookArmed = b->sdrGammaHookArmed;
    // The splice latch follows the block only when it is the session's current dwm.exe that wrote it (a block left by
    // a dwm.exe that has restarted says nothing about the one running now). Clearing is
    // IsDwmSdrGammaSplicedForCurrentDwm's alone: it knows the marker event and the current pid.
    if (out.dwmPid != 0 && out.sdrGammaSpliceCount > 0u && out.dwmPid == CurrentSessionDwmPidCached())
        g_sdrGammaSplicedDwmPid.store(out.dwmPid, std::memory_order_release);
    return true;
}

// ---------------------------------------------------------------------------
// CP4: live activation and live revert of the per-surface SDR gamma 2.2
// ---------------------------------------------------------------------------

const char* Cp4LiveStateName(Cp4LiveState s) {
    switch (s) {
    case Cp4LiveState::Off:         return "off";
    case Cp4LiveState::Arming:      return "arming";
    case Cp4LiveState::Engaging:    return "engaging";
    case Cp4LiveState::Active:      return "active";
    case Cp4LiveState::Disengaging: return "disengaging";
    case Cp4LiveState::Restoring:   return "restoring";
    case Cp4LiveState::Stranded:    return "stranded";
    }
    return "off";
}

Cp4LiveAction PlanCp4LiveStep(const Cp4LiveInputs& in) {
    Cp4LiveAction a;
    const bool capKnown = in.capability >= 0;
    const bool passiveDll = capKnown && in.capability < 2;        // an older DLL, or an unverified dwmcore
    const bool live = in.capability >= 2 || (!capKnown && in.predictedLive);
    // Never without a DLL to hand over to: attached, or on its way (an injection under way).
    const bool mayEngage = in.want && live && !in.retryBlocked && (in.hookActive || in.attachPending);
    // A sweep finished since Engaging began. (`!=`, not `>`: the serial is the DLL's and starts over with a new DLL.)
    const bool sweepNew = in.statusValid && in.serial != in.startSerial;
    // A fault inside the eviction's second phase: the DLL sweeps no more and reports capability 0 from then on, so it
    // also reads as a passive DLL. It is asked BEFORE `passiveDll` in Engaging / Active: the flag is withdrawn and the
    // longest backoff runs (the passive branch would have left the flag published and never counted the failure).
    const bool faulted = in.statusValid && in.lastResult == DWM_HOOK_SDR_SWEEP_FAULT_PHASE2;
    // Mixed HDR + ACM SDR: the template the DLL latched against the one the published config asks for. They differ
    // for the moment between a display entering or leaving ACM SDR and the DLL's next sweep (which runs inside a
    // present: a still desktop has none until one is asked for).
    const bool guardMatches = !in.statusValid || (in.acmGuarded != 0u) == in.wantAcmGuard;
    Cp4LiveState next = in.state;
    auto withdraw = [&]() { next = Cp4LiveState::Disengaging; a.publishConfig = true; a.recompose = in.hookActive; };
    auto engage = [&]() { next = Cp4LiveState::Engaging; a.publishConfig = true; a.recompose = in.hookActive; };

    switch (in.state) {
    case Cp4LiveState::Off:
        // The MHC variants step aside first: nothing is published in this step.
        if (mayEngage) { next = Cp4LiveState::Arming; a.reconcileMhc = true; }
        break;

    case Cp4LiveState::Arming:
        if (!in.want || !live) {
            next = Cp4LiveState::Restoring;                       // nothing was published: only the hold to give back
        } else if (!in.mhcSyncPending && (!in.hookActive || in.stateAgeMs >= kCp4ArmSettleMs)) {
            // No HDR variant carries desktop gamma any more, and the swap has had its moment to reach scanout (no
            // hook attached yet: the injection takes longer than that by itself).
            engage();
        } else {
            a.reconcileMhc = in.mhcSyncPending;                   // a swap that had to wait (a dialog, the maintenance lock)
        }
        break;

    case Cp4LiveState::Engaging:
        if (!in.want) {
            withdraw();
        } else if (faulted) {
            withdraw();                                           // (before passiveDll: a faulted DLL reports capability 0)
            a.engageFailed = true;
        } else if (passiveDll) {
            next = Cp4LiveState::Restoring;                       // the flag stays, by the passive rule; the marker rules MHC
        } else if (!in.hookActive) {
            // Waiting for a DLL: the timeout runs from its attach. With no injection under way and none arriving
            // (the hook stood down, was lost for good) the variants are not kept aside for nothing.
            if (in.attachPending) a.restartClock = true;
            else if (in.stateAgeMs >= kCp4EngageTimeoutMs) withdraw();
        } else if (sweepNew && (in.lastResult == DWM_HOOK_SDR_SWEEP_ABORT_PHASE1 || in.rewriteFailures > 0)) {
            withdraw();
            a.engageFailed = true;
        } else if (in.statusValid && in.latched == 1 && in.lastResult == DWM_HOOK_SDR_SWEEP_OK && in.rewriteFailures == 0 &&
                   guardMatches &&                                // the latch is on the template the config asks for
                   (sweepNew || in.stateAgeMs >= kCp4EngageStableMs)) {
            next = Cp4LiveState::Active;
            a.engaged = true;
            a.recompose = in.evicted > 0;                         // an idle desktop repaints with the new shaders now
        } else if (in.stateAgeMs >= kCp4EngageTimeoutMs) {
            if (!in.statusValid) {
                next = Cp4LiveState::Restoring;                   // a DLL that reports nothing is a passive one
                a.concludePassive = true;
            } else {
                withdraw();
                a.engageFailed = true;
            }
        } else {
            a.recompose = true;                                   // the sweep runs inside a present: a still desktop has none
        }
        break;

    case Cp4LiveState::Active:
        if (!in.want) {
            withdraw();
        } else if (faulted) {
            withdraw();                                           // (before passiveDll: a faulted DLL reports capability 0)
            a.engageFailed = true;
        } else if (passiveDll) {
            next = Cp4LiveState::Restoring;
        } else if (!in.hookActive) {
            next = Cp4LiveState::Engaging;                        // the flag stays published for the DLL that returns
        } else if (in.statusValid && in.rewriteFailures > 0) {
            withdraw();
            a.engageFailed = true;
        } else if (in.statusValid && in.latched == 0) {
            next = Cp4LiveState::Engaging;                        // a new DLL or a fresh device: the latch is proven again
            a.recompose = true;
        } else if (!guardMatches) {
            // The ACM guard moved under a latched DLL (a display entered or left ACM SDR): the DLL swaps its template
            // in its next sweep, which needs a present. Proven again through Engaging, which keeps asking for one and
            // rolls back (with the backoff) if the DLL never gets there — never a silent "active" on the wrong template.
            next = Cp4LiveState::Engaging;
            a.recompose = true;
        } else {
            a.reconcileMhc = in.mhcSyncPending;                   // e.g. the ACM guard's set of displays moved
        }
        break;

    case Cp4LiveState::Disengaging: {
        // Clean: this dwm.exe's marker is reset, and a DLL that reports says the same.
        const bool clean = !in.markerSignaled &&
                           (!in.hookActive || !in.statusValid || (in.latched == 0 && in.spliced == 0));
        if (passiveDll) {
            next = Cp4LiveState::Restoring;                       // nothing can be evicted live: the marker rules MHC
        } else if (clean) {
            if (mayEngage) engage();                              // wanted again before the hold was given back
            else { next = Cp4LiveState::Restoring; a.recompose = in.hookActive; }   // stock shaders on a still desktop too
        } else if (in.stateAgeMs >= kCp4DisengageTimeoutMs) {
            next = in.markerSignaled ? Cp4LiveState::Stranded : Cp4LiveState::Restoring;
        } else {
            a.recompose = in.hookActive;
        }
        break;
    }

    case Cp4LiveState::Restoring:
        next = Cp4LiveState::Off;
        a.reconcileMhc = true;                                    // the hold is gone: the variants follow the setting again
        break;

    case Cp4LiveState::Stranded:
        if (passiveDll || !in.markerSignaled) {
            next = Cp4LiveState::Restoring;                       // a new dwm.exe, or the splice reverted on a fresh device
        } else if (in.hookActive && in.statusValid && in.newAttachSinceStranded) {
            if (mayEngage) engage();
            else withdraw();                                      // the new DLL's sweep repairs what the old one left
        }
        break;
    }

    a.next = next;
    a.holdMhcDg = next == Cp4LiveState::Arming || next == Cp4LiveState::Engaging || next == Cp4LiveState::Active ||
                  next == Cp4LiveState::Disengaging || next == Cp4LiveState::Stranded;
    a.publishHook = next == Cp4LiveState::Engaging || next == Cp4LiveState::Active;
    a.liveGate = live || (next != Cp4LiveState::Off && next != Cp4LiveState::Restoring);
    const bool moved = next != in.state;
    a.fastTick = (next == Cp4LiveState::Arming && (moved || in.stateAgeMs < kCp4ArmFastWindowMs)) ||
                 (next == Cp4LiveState::Engaging && in.hookActive) ||
                 next == Cp4LiveState::Disengaging || next == Cp4LiveState::Restoring;
    return a;
}

// The machine's memory. GUI thread only (the tick), apart from the atomics declared above the public API.
static ULONGLONG s_cp4EnteredMs = 0;
static uint32_t s_cp4StartSerial = 0;
static int s_cp4Failures = 0;
static ULONGLONG s_cp4RetryNotBeforeMs = 0;
static uint32_t s_cp4StrandedEpoch = 0;
static DWORD s_cp4DwmPid = 0;
static bool s_cp4StartPending = false;    // an injection is under way: until the DLL's attach notice (or a stop)
static ULONGLONG s_cp4StartPendingMs = 0;
static bool s_cp4Stopped = false;         // the live layers are going down: "off" until the next start
static bool s_cp4PublishOwed = false;     // a publish found the injection lock taken: again on the next tick
static uint32_t s_cp4LastKeepDgMask = 0;

Cp4LiveState Cp4LiveStateNow() { return static_cast<Cp4LiveState>(g_cp4State.load(std::memory_order_acquire)); }
bool Cp4HoldsMhcDesktopGamma() { return g_cp4HoldMhcDg.load(std::memory_order_acquire); }
bool IsCp4AcmGuardActive() { return g_cp4AcmGuard.load(std::memory_order_acquire); }
uint32_t Cp4AcmGuardKeepDgMask() {
    return g_cp4AcmGuard.load(std::memory_order_acquire) ? g_cp4AcmGuardKeepDgMask.load(std::memory_order_acquire) : 0u;
}

// The status tail, only when it is the attached DLL's in this session's dwm.exe (the block is emptied before every
// injection, and the v1 head names the dwm.exe that wrote it).
static bool ReadCp4StatusForCurrentDwm(DwmHookSdrGammaStatus& st) {
    if (!ReadDwmHookSdrGammaStatus(st)) return false;
    const DwmHookTelemetryBlock* b = g_telemetryPtr.load(std::memory_order_acquire);
    if (!b || b->magic != DWM_HOOK_TELEMETRY_MAGIC) return false;
    const DWORD cur = CurrentSessionDwmPidCached();
    return cur != 0 && b->dwmPid == cur;
}

bool IsCp4LiveEvictActive() {
    DwmHookSdrGammaStatus st = {};
    if (!ReadCp4StatusForCurrentDwm(st) || st.capability < 2u) return false;
    if (!IsDwmHookActive()) return false;
    const Cp4LiveState s = Cp4LiveStateNow();
    return st.latched != 0u || st.spliced != 0u || s == Cp4LiveState::Engaging || s == Cp4LiveState::Active;
}

bool Cp4SuppressesGammaWhitelist() {
    // Atomics only (no kernel object, no process list): the whitelist thread and the UI snapshot ask on every tick.
    // The cached splice verdict is kept current by the hook watchdog, the MHC verify tick and the live machine.
    // Deliberately NOT "the switch is on": with the hook detached, an engage rolled back into its backoff, or a
    // passive DLL that has not spliced, the HDR MHC variant with desktop gamma is what is on screen — the whitelist
    // must still switch it off for a listed app, and the hotkey / UI must act on it.
    // The user's pause counts: nothing applies gamma then (the MHC variants keep it out too), the hotkey and the UI
    // switch are what bring it back, and there is no MHC desktop gamma on screen for the whitelist to switch off.
    if (!g_dwmHookMode.load() || !g_dwmHookSdrGamma22.load()) return false;
    return Cp4HoldsMhcDesktopGamma() || IsDwmSdrGammaSplicedCached();   // (the cached verdict includes the pause)
}

int DwmHookCompositionPatchState() {
    DwmHookSdrGammaStatus st = {};
    if (!ReadCp4StatusForCurrentDwm(st) || (st.hookCaps & DWM_HOOK_CAP_KNOWN) == 0u) return -1;
    return (st.hookCaps & DWM_HOOK_CAP_COMPOSITION_PATCHES) != 0u ? 1 : 0;
}

bool DwmHookHasCompositionPatches() {
    return DwmHookCompositionPatchState() != 0;   // not reported (an older DLL always installed them): true
}

// The attached DLL's word on whether fullscreen games can flip natively (selective-iFlip hooks installed, OR
// attached for SDR gamma 2.2 alone with zero composition-forcing patches): false only when it reports caps that
// have composition patches without selective iFlip. An older DLL (no caps), or one that has not written its status
// yet: the switch decides, as it always did.
static bool ResidentDllHasSelectiveIFlip() {
    DwmHookSdrGammaStatus st = {};
    if (ReadCp4StatusForCurrentDwm(st) && (st.hookCaps & DWM_HOOK_CAP_KNOWN) != 0u)
        return (st.hookCaps & DWM_HOOK_CAP_SELECTIVE_IFLIP) != 0u ||
               (st.hookCaps & DWM_HOOK_CAP_COMPOSITION_PATCHES) == 0u;
    return true;
}

bool IsDwmHookSelectiveIFlipEffective() {
    if (!g_dwmHookMode.load() || !g_dwmHookSelectiveIFlip.load()) return false;   // the usual case: two atomics
    return IsDwmHookActive() && ResidentDllHasSelectiveIFlip();
}

bool IsDwmHookSelectiveIFlipExpected() {
    if (!g_dwmHookMode.load() || !g_dwmHookSelectiveIFlip.load()) return false;   // the usual case: two atomics
    return !IsDwmHookActive() || ResidentDllHasSelectiveIFlip();                   // none resident: the request stands
}

bool IsDwmHookSdrGammaArmed() {
    if (!IsDwmHookActive()) return false;
    DwmHookTelemetryBlock tb = {};
    if (!ReadDwmHookTelemetry(tb)) return false;
    const DWORD cur = CurrentSessionDwmPidCached();
    if (cur == 0 || tb.dwmPid != cur) return false;
    return (tb.sdrGammaHookArmed & DWM_HOOK_SDR_GAMMA_FLAG_ARMED) != 0u;
}

static bool OnHubThread() {
    return g_gui.hwndMain && GetWindowThreadProcessId(g_gui.hwndMain, nullptr) == GetCurrentThreadId();
}

void RequestCp4LiveTick() {
    if (!g_gui.hwndMain) return;
    if (g_cp4TickPosted.exchange(true, std::memory_order_acq_rel)) return;   // one is on its way
    if (!PostMessage(g_gui.hwndMain, WM_TIMER, CP4_LIVE_TIMER_ID, 0)) g_cp4TickPosted.store(false, std::memory_order_release);
}

// Stores what a step decided. The order matters to readers on other threads: a state that holds is stored hold first,
// a state that publishes is stored gate first, so nobody reads "published" without "held".
static void StoreCp4Outputs(const Cp4LiveAction& a) {
    if (a.holdMhcDg) g_cp4HoldMhcDg.store(true, std::memory_order_release);
    if (a.liveGate) g_cp4LiveGate.store(true, std::memory_order_release);
    g_cp4PublishHook.store(a.publishHook, std::memory_order_release);
    if (!a.liveGate) g_cp4LiveGate.store(false, std::memory_order_release);
    if (!a.holdMhcDg) g_cp4HoldMhcDg.store(false, std::memory_order_release);
    g_cp4State.store(static_cast<uint8_t>(a.next), std::memory_order_release);
}

static bool Cp4WantNow() {
    if (!g_dwmHookSdrGamma22.load() || !g_dwmHookMode.load()) return false;
    if (g_appShuttingDown.load() || s_cp4Stopped) return false;
    if (IsCalibrationSessionActive() || MhcPreviewActive()) return false;
    // An injection is under way: the DLL hooks CreatePixelShader (and with it gets its live eviction) only when the
    // flag is in the config it reads at its attach — for that one moment the rule is the switch alone, as it always
    // was. The first tick after the attach applies the rest (user pause, no HDR display: withdrawn live).
    if (s_cp4StartPending) return true;
    if (g_sdrGammaHotkeyPaused.load(std::memory_order_acquire)) return false;
    if (!g_gui.isRunning) return false;
    // Per-surface BoostSDRLuminance never touches native HDR10 PQ surfaces (mpv, DaVinci Resolve, HDR games),
    // so the global Desktop Gamma whitelist is intentionally ignored when surface swap is enabled.
    return AnyDxgiMonitorHdr();
}

void TickCp4LiveStateMachine(const char* why) {
    if (g_gui.hwndMain && !OnHubThread()) { RequestCp4LiveTick(); return; }
    g_cp4TickPosted.store(false, std::memory_order_release);
    // An injection that never reported back (it failed without a notice): the start is over.
    if (s_cp4StartPending && GetTickCount64() - s_cp4StartPendingMs > 30000ull) s_cp4StartPending = false;

    // A new dwm.exe starts with a stock shader cache and a new DLL: what failed in the old one says nothing here.
    const DWORD dwmPid = CurrentSessionDwmPidCached();
    if (dwmPid != s_cp4DwmPid) {
        s_cp4DwmPid = dwmPid;
        s_cp4Failures = 0;
        s_cp4RetryNotBeforeMs = 0;
    }
    if (!g_dwmHookSdrGamma22.load()) { s_cp4Failures = 0; s_cp4RetryNotBeforeMs = 0; }

    bool fast = false;
    for (int step = 0; step < 6; step++) {
        const ULONGLONG now = GetTickCount64();
        Cp4LiveInputs in;
        in.state = Cp4LiveStateNow();
        in.stateAgeMs = now - s_cp4EnteredMs;
        in.startSerial = s_cp4StartSerial;
        in.want = Cp4WantNow();
        // At rest with nothing asked for and nothing held, the machine reads no kernel object and no settings.
        if (in.state == Cp4LiveState::Off && !in.want) {
            Cp4LiveAction rest;
            rest.next = Cp4LiveState::Off;
            const int predicted = g_cp4Predicted.load(std::memory_order_acquire);
            DwmHookSdrGammaStatus st = {};
            const bool valid = ReadCp4StatusForCurrentDwm(st);
            // No status: live only where a staged resolution.dat said so (nothing staged yet = the passive rule, the
            // flag in a config no DLL reads; an injection plans with "assumed live" through Cp4LivePrepareForStart).
            rest.liveGate = valid ? st.capability >= 2u : predicted > 0;
            StoreCp4Outputs(rest);
            break;
        }
        in.hookActive = IsDwmHookActive();
        in.attachPending = s_cp4StartPending;
        DwmHookSdrGammaStatus st = {};
        in.statusValid = in.hookActive && ReadCp4StatusForCurrentDwm(st);
        if (in.statusValid) {
            in.capability = static_cast<int>(st.capability);
            in.serial = st.serial;
            in.latched = st.latched;
            in.spliced = st.spliced;
            in.lastResult = st.lastResult;
            in.rewriteFailures = st.rewriteFailures;
            in.evicted = st.evicted;
            in.acmGuarded = st.acmGuarded;
            // The attached DLL said it is passive (an older build, an unverified dwmcore, a faulted sweep): what the
            // staged resolution.dat promised no longer holds for it. Everything that reads the prediction while no
            // status is valid (the rest branch below, the exit's release) plans with the passive rule from now on; the
            // next injection stages afresh and predicts again.
            if (st.capability < 2u) g_cp4Predicted.store(0, std::memory_order_release);
        }
        // The guard the last publish decided (g_cp4AcmGuard) against the template the DLL latched: compared in Active
        // and Engaging (PlanCp4LiveStep), so a display entering or leaving ACM SDR converges without a re-injection.
        in.wantAcmGuard = IsCp4AcmGuardActive();
        in.predictedLive = g_cp4Predicted.load(std::memory_order_acquire) != 0;
        in.retryBlocked = now < s_cp4RetryNotBeforeMs;
        in.newAttachSinceStranded = g_cp4AttachEpoch.load(std::memory_order_acquire) != s_cp4StrandedEpoch;
        in.markerSignaled = IsDwmSdrGammaSplicedForCurrentDwm();
        if (in.state == Cp4LiveState::Arming || in.state == Cp4LiveState::Active)
            in.mhcSyncPending = MhcDesktopGammaPermSyncPending();

        const Cp4LiveAction a = PlanCp4LiveStep(in);
        const bool moved = a.next != in.state;
        const bool heldBefore = g_cp4HoldMhcDg.load(std::memory_order_acquire);
        const bool publishedBefore = g_cp4PublishHook.load(std::memory_order_acquire);
        StoreCp4Outputs(a);
        if (moved || a.restartClock) {
            s_cp4EnteredMs = now;
            s_cp4StartSerial = (a.next == Cp4LiveState::Engaging && in.statusValid && !a.restartClock) ? in.serial : 0u;
        }
        if (moved) {
            std::cout << "[SDR gamma 2.2] " << Cp4LiveStateName(in.state) << " -> " << Cp4LiveStateName(a.next)
                      << " (" << (why ? why : "") << ")" << std::endl;
            if (a.next == Cp4LiveState::Stranded) {
                s_cp4StrandedEpoch = g_cp4AttachEpoch.load(std::memory_order_acquire);
                std::cout << "[SDR gamma 2.2] the DWM hook did not confirm the revert and the splice marker is still set: "
                             "the HDR MHC profiles keep desktop gamma out until it clears" << std::endl;
            }
        }
        if (a.engaged) { s_cp4Failures = 0; s_cp4RetryNotBeforeMs = 0; }
        if (a.engageFailed) {
            // Not again at once: every attempt swaps the MHC variants. 30 s, 1 min, ... up to about 16 min; a fault
            // inside the sweep (the DLL sweeps no more) waits the longest from the start.
            const bool fault = in.statusValid && in.lastResult == DWM_HOOK_SDR_SWEEP_FAULT_PHASE2;
            const int stepUp = fault ? 5 : (std::min)(s_cp4Failures, 5);
            s_cp4Failures++;
            s_cp4RetryNotBeforeMs = now + (30000ull << stepUp);
            std::cout << "[SDR gamma 2.2] the DWM hook did not take the live switch (result " << in.lastResult
                      << ", rewrite failures " << in.rewriteFailures << (in.statusValid ? "" : ", no status")
                      << "): rolled back" << std::endl;
        }
        if (a.concludePassive) g_cp4Predicted.store(0, std::memory_order_release);
        // The cached verdict the overlay reads follows the hold (IsDwmSdrGammaSplicedForCurrentDwm publishes it).
        if (heldBefore != a.holdMhcDg) IsDwmSdrGammaSplicedForCurrentDwm();
        // The variants first on the way in (a.reconcileMhc with the hold just set), the flag first on the way out.
        // (Not after a remove-everything: a swap would bake a profile of ours again.)
        if (a.reconcileMhc && !uninst::UninstallRan()) ReconcileMhcDesktopGammaPerm();
        if (a.publishConfig || publishedBefore != a.publishHook) s_cp4PublishOwed = true;
        if (s_cp4PublishOwed && TryUpdateDwmHookSharedConfig()) s_cp4PublishOwed = false;
        if (a.recompose && !s_cp4PublishOwed) RequestDesktopRecompose(/*immediate=*/true);
        fast = a.fastTick || s_cp4PublishOwed;
        if (!moved) break;
    }

    // The ACM guard's set of exempt displays moved (a display entered or left ACM SDR, an SDR white level crossed
    // 81 nits): the variants follow (cheap when they already agree).
    const uint32_t keepMask = Cp4AcmGuardKeepDgMask();
    if (keepMask != s_cp4LastKeepDgMask) {
        s_cp4LastKeepDgMask = keepMask;
        if ((Cp4HoldsMhcDesktopGamma() || IsDwmSdrGammaSplicedCached()) && !uninst::UninstallRan())
            ReconcileMhcDesktopGammaPerm();
    }

    if (g_gui.hwndMain && OnHubThread()) {
        if (fast && !g_appShuttingDown.load()) SetTimer(g_gui.hwndMain, CP4_LIVE_TIMER_ID, kCp4FastTickMs, nullptr);
        else KillTimer(g_gui.hwndMain, CP4_LIVE_TIMER_ID);
    }
}

void Cp4LivePrepareForStart() {
    if (g_gui.hwndMain && !OnHubThread()) return;
    s_cp4Stopped = false;
    s_cp4StartPending = true;
    s_cp4StartPendingMs = GetTickCount64();
    // A new DLL is a new attempt: what an earlier one refused does not hold it back.
    s_cp4RetryNotBeforeMs = 0;
    TickCp4LiveStateMachine("injection");
}

void Cp4LiveNoteHookAttached() {
    g_cp4AttachEpoch.fetch_add(1, std::memory_order_acq_rel);
    if (!g_gui.hwndMain || OnHubThread()) s_cp4StartPending = false;   // (WM_DWMHOOK_INJECTED: the GUI thread)
}

void Cp4LiveNoteStartFailed() {
    // s_cp4StartPending is the GUI thread's: from anywhere else only the tick is asked for (the rule then ends at its
    // 30 s timeout, as before).
    if (g_gui.hwndMain && !OnHubThread()) { RequestCp4LiveTick(); return; }
    // No DLL is coming from that injection: "want" no longer follows the switch alone, and an Engaging machine stops
    // restarting its clock for an attach (PlanCp4LiveStep: attachPending) — with no hook it withdraws after its
    // timeout and the HDR MHC variants get their desktop gamma back, instead of staying aside for up to 30 s more.
    s_cp4StartPending = false;
    TickCp4LiveStateMachine("inject failed");
}

uint32_t DwmHookInjectSerial() { return g_hookInjectSerial.load(std::memory_order_acquire); }

bool DwmHookPublishedConfigHasRenderWork() {
    // This process is the config's only writer, always under g_dwmInjectMutex: with the lock the mapped copy is whole.
    // Never waited for (GUI thread): an injection holds it for seconds, and the next reconcile asks again.
    std::unique_lock<std::recursive_mutex> lock(g_dwmInjectMutex, std::try_to_lock);
    if (!lock.owns_lock() || !g_sharedMemPtr) return false;
    // The DLL's own attach rule (dllmain.cpp, hasRenderWork), for the part that travels in the config.
    const DwmHookSharedConfig& cfg = *g_sharedMemPtr;
    if (cfg.mhcPreviewGen != 0u || cfg.mhcStandingGen != 0u) return true;
    const uint32_t n = (std::min)(cfg.numMonitors, static_cast<uint32_t>(MAX_DWM_HOOK_MONITORS));
    for (uint32_t i = 0; i < n; i++)
        if (cfg.monitors[i].tonemapEnabled != 0u) return true;
    if (g_sharedMemBytes >= sizeof(DwmHookSharedConfigV2)) {
        const DwmHookSharedConfigV2& v2 = *reinterpret_cast<const DwmHookSharedConfigV2*>(g_sharedMemPtr);
        constexpr uint32_t kExtraModules =
            DWM_HOOK_POLICY_DEBAND | DWM_HOOK_POLICY_WARMTH | DWM_HOOK_POLICY_ANALYSIS_MASK;
        for (uint32_t i = 0; i < n; i++)
            if ((v2.ext.mon[i].policyFlags & kExtraModules) != 0u) return true;
    }
    return false;
}

bool Cp4LiveBeginStop(bool stopping) {
    if (g_gui.hwndMain && !OnHubThread()) return false;
    if (stopping) {
        s_cp4Stopped = true;        // (g_gui.isRunning stays true for most of a stop: this is what says "off")
        s_cp4StartPending = false;
    }
    const bool published = g_cp4PublishHook.load(std::memory_order_acquire);
    // Not stopping (calibration.enter): the session itself makes `want` false. Engaging / Active -> Disengaging, the
    // flag withdrawn.
    TickCp4LiveStateMachine(stopping ? "stop" : "withdrawn");
    return published;
}

void Cp4LiveNoteStarted() {
    if (g_gui.hwndMain && !OnHubThread()) return;
    s_cp4Stopped = false;
    TickCp4LiveStateMachine("started");
}

void Cp4LiveReleaseForExit() {
    Cp4LiveAction off;
    off.next = Cp4LiveState::Off;
    off.liveGate = g_cp4Predicted.load(std::memory_order_acquire) > 0;
    StoreCp4Outputs(off);
    s_cp4PublishOwed = false;
    IsDwmSdrGammaSplicedForCurrentDwm();   // the cached verdict without the hold
}

void ResetCp4LiveForTest() {
    Cp4LiveAction off;
    StoreCp4Outputs(off);
    g_sdrGammaHotkeyPaused.store(false, std::memory_order_release);
    g_cp4Predicted.store(-1, std::memory_order_release);
    g_cp4AcmGuard.store(false, std::memory_order_release);
    g_cp4AcmGuardKeepDgMask.store(0, std::memory_order_release);
    g_cp4TickPosted.store(false, std::memory_order_release);
    s_cp4EnteredMs = 0; s_cp4StartSerial = 0; s_cp4Failures = 0; s_cp4RetryNotBeforeMs = 0;
    s_cp4StrandedEpoch = 0; s_cp4DwmPid = 0; s_cp4StartPending = false; s_cp4Stopped = false;
    s_cp4PublishOwed = false; s_cp4LastKeepDgMask = 0;
}

bool CreateDwmHookSharedMemory()
{
    std::lock_guard<std::recursive_mutex> lock(g_dwmInjectMutex);
    EnsureDwmHookFaldStatus();   // the DLL opens it from its present path (not fatal without it: no status shown)
    EnsureDwmHookTelemetry();    // positive per-monitor present/LUT/FALD telemetry
    const bool freshMain = !g_sharedMemPtr;

    if (freshMain) {
        // V2 shared config: head (464 B) + FALD tuning tail (1040 B) + V2 ext (784 B).
        // Older DLLs map 464 B or 1504 B and keep reading head / tail cleanly without seeing V2 ext.
        bool preexisting = false;
        g_sharedMemHandle = CreateHookObject(DwmHookObjectKind::SectionHostWritesDllReads, L"Shared config",
            [](SECURITY_ATTRIBUTES* sa) {
                return CreateFileMappingW(INVALID_HANDLE_VALUE, sa, PAGE_READWRITE, 0, sizeof(DwmHookSharedConfigV2),
                                          DWM_HOOK_CONFIG_NAME);
            }, &preexisting);

        if (!g_sharedMemHandle) {
            std::wcerr << L"[DWM Hook] Failed to create shared memory: " << GetLastError() << std::endl;
            return false;
        }

        // A pre-existing section from an older DLL keeps its smaller size: cascade V2 -> Ex -> head cleanly.
        g_sharedMemBytes = sizeof(DwmHookSharedConfigV2);
        g_sharedMemPtr = static_cast<DwmHookSharedConfig*>(
            MapViewOfFile(g_sharedMemHandle, FILE_MAP_WRITE, 0, 0, g_sharedMemBytes));
        if (!g_sharedMemPtr && preexisting) {
            g_sharedMemBytes = sizeof(DwmHookSharedConfigEx);
            g_sharedMemPtr = static_cast<DwmHookSharedConfig*>(
                MapViewOfFile(g_sharedMemHandle, FILE_MAP_WRITE, 0, 0, g_sharedMemBytes));
            if (g_sharedMemPtr)
                std::wcout << L"[DWM Hook] Shared memory pre-existed at v1 size (Ex): V2 ext not written" << std::endl;
        }
        if (!g_sharedMemPtr && preexisting) {
            g_sharedMemBytes = sizeof(DwmHookSharedConfig);
            g_sharedMemPtr = static_cast<DwmHookSharedConfig*>(
                MapViewOfFile(g_sharedMemHandle, FILE_MAP_WRITE, 0, 0, g_sharedMemBytes));
            if (g_sharedMemPtr)
                std::wcout << L"[DWM Hook] Shared memory pre-existed at head-only size: FALD tuning tail not written" << std::endl;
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
// never change a pixel. The hook itself reads no file (dwm.exe); the host keeps a memo per (position, mode) keyed on
// the panel's host-wide infoEpoch and the conv cache file's (path, size, mtime). The cache file is re-stamped only when
// this process stored a record (FaldConvTuneCacheGeneration), the panel changed, or a while passed (another writer);
// every other call is a few compares. Under g_dwmInjectMutex.
// The panel lattice and starfield AUTO facts come directly from HookFaldPanel::sentInfo / heldInfo / baseInfo (parsed
// once from the exact bytes staged or delivered live — zero panel-file I/O under g_dwmInjectMutex).
struct HookConvHintMemo {
    int left = 0, top = 0;
    bool hdr = false;
    uint32_t panelInfoEpoch = 0;                // matches HookFaldPanel::infoEpoch
    bool latticeOk = false;                     // the file parsed (and is the bytes the hook holds)
    unsigned int cols = 0, rows = 0, sub = 0, wt = 0, ht = 0, we = 0, he = 0;
    FaldStarPanelFacts starFacts;               // of the same bytes; {} (valid = false: the v1 numbers) while !latticeOk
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

// The memo of the hook's entry (left, top, hdr), brought up to date: the conv hint (0 = no record knows the key) and the
// starfield's panel facts (from the in-memory parsed HookFaldPanelInfo — never reads panel files from disk). null = the
// hook holds no panel file there. Call under g_dwmInjectMutex, never under g_monitorSettingsMutex, and copy what is needed.
static const HookConvHintMemo* HookConvHintFor(int left, int top, bool hdr)
{
    const HookFaldPanel* held = FindHookFaldPanel(left, top, hdr);
    if (!held || held->wantPath.empty()) return nullptr;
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
    const bool panelSame = m->everChecked && m->panelInfoEpoch == held->infoEpoch;
    const uint32_t gen = FaldConvTuneCacheGeneration();
    const unsigned long long now = GetTickCount64();
    if (panelSame && m->storeGen == gen && now - m->checkedMs < HOOK_CONV_HINT_RECHECK_MS) return m;
    const bool firstCheck = !m->everChecked;
    m->everChecked = true;
    m->checkedMs = now;
    m->storeGen = gen;
    bool relook = !panelSame;
    if (!panelSame) {
        m->panelInfoEpoch = held->infoEpoch;
        const HookFaldPanelInfo& info = held->sentInfo;
        m->latticeOk = info.ok;
        m->cols = info.cols; m->rows = info.rows; m->sub = info.sub;
        m->wt = info.wt; m->ht = info.ht; m->we = info.we; m->he = info.he;
        m->starFacts = info.starFacts;
        relook = true;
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
    if (!relook) return m;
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
    return m;
}

static void UpdateDwmHookSharedConfigLocked();

// What the last published config made the hook render, and which monitors it had in VRR passthrough (bit i = monitor
// i of that config). Under g_dwmInjectMutex. Both are zeroed when the shared memory closes (CloseDwmHookSharedMemory):
// the next mapping is a new hook, and its first publish must not be compared with the previous hook's last one (as
// function-local statics they outlived every re-injection, and the first publish after one asked for a recomposition
// against a config the new DLL never saw).
static uint64_t s_lastRenderHash = 0;
static uint32_t s_lastVrrPassthroughMask = 0;

void UpdateDwmHookSharedConfig()
{
    std::lock_guard<std::recursive_mutex> lock(g_dwmInjectMutex);
    UpdateDwmHookSharedConfigLocked();
}

bool TryUpdateDwmHookSharedConfig(bool invalidateDxgi)
{
    std::unique_lock<std::recursive_mutex> lock(g_dwmInjectMutex, std::try_to_lock);
    if (!lock.owns_lock()) return false;
    if (invalidateDxgi) {
        g_dxgiCacheValid = false;
        g_anyDxgiMonitorFp16Known.store(false, std::memory_order_release);
    }
    UpdateDwmHookSharedConfigLocked();
    return true;
}

static void UpdateDwmHookSharedConfigLocked()
{
    if (!g_sharedMemPtr) return;

    DwmHookSharedConfigV2 v2 = {};
    DwmHookSharedConfigEx& ex = v2.ex;
    DwmHookSharedConfig& cfg = ex.head;
    ex.tail.magic = DWM_HOOK_TAIL_MAGIC;
    ex.tail.layoutVersion = DWM_HOOK_TAIL_LAYOUT_VERSION;
    ex.tail.tuningBytes = sizeof(DwmHookFaldTuning);
    v2.ext.magic = DWM_HOOK_EXT_MAGIC;
    v2.ext.version = DWM_HOOK_EXT_VERSION;
    v2.ext.entryBytes = sizeof(DwmHookMonitorExt);
    v2.ext.globalFlags = 0u;
    // The global flags are the REQUEST (the switch): the DLL reads them at its attach and installs what it can.
    const bool selectiveIFlipOn = g_dwmHookSelectiveIFlip.load();
    if (selectiveIFlipOn) {
        v2.ext.globalFlags |= DWM_HOOK_GLOBAL_SELECTIVE_IFLIP;
        if (g_dwmHookSelectiveMpo.load())
            v2.ext.globalFlags |= DWM_HOOK_GLOBAL_SELECTIVE_MPO;
    }
    // The per-monitor VRR passthrough policy is a statement about what the hook DOES: only where the attached DLL
    // confirms its selective-iFlip hooks went in (DWM_HOOK_CAP_SELECTIVE_IFLIP; an older DLL: the switch, as before).
    // With the switch on but the hooks missing, every monitor stays composed and shaded — a passthrough bit would only
    // park the FALD kick window and keep the recompose window off a monitor the hook still draws.
    // While no DLL is attached yet (an injection's first publish) the request stands, so the attach-time config
    // already names a whitelisted game's monitor.
    const bool vrrPassthroughPolicyOn = selectiveIFlipOn && IsDwmHookSelectiveIFlipExpected();
    // Calibration session (calibration.enter .. exit) or live MHC edit: suppress CP5 viewing/diagnostic modules
    // and the SDR Gamma 2.2 hook arm flag so patches/live previews are never altered unexpectedly.
    const bool calibActive = IsCalibrationSessionActive();
    const bool liveEditActive = MhcPreviewActive();
    const bool sdrGamma22Want = g_dwmHookSdrGamma22.load() && !calibActive && !liveEditActive &&
                                !g_sdrGammaHotkeyPaused.load(std::memory_order_acquire);
    const bool acmWideResidualOn = g_dwmHookAcmWideResidual.load();
    const bool bt2390ChromaOn = g_dwmHookBt2390ChromaScale.load();
    float debandStrength = calibActive ? 0.0f : g_dwmHookDebandStrength.load();
    if (!std::isfinite(debandStrength) || debandStrength < 0.0f) debandStrength = 0.0f;
    if (debandStrength > 1.0f) debandStrength = 1.0f;
    const bool debandOn = (debandStrength > 0.0f);
    const float warmthKelvin = calibActive ? 6500.0f : g_dwmHookWarmthKelvin.load();
    const bool warmthOn = (std::isfinite(warmthKelvin) && warmthKelvin > 0.0f && std::fabs(warmthKelvin - 6500.0f) >= 1.0f);
    float warmthMat[9] = { 1,0,0, 0,1,0, 0,0,1 };
    if (warmthOn) dlut_cat16::ComputeCat16WarmthMatrix(warmthKelvin, warmthMat);
    int analysisMode = calibActive ? 0 : g_dwmHookAnalysisMode.load();
    if (analysisMode < 0 || analysisMode > 3) analysisMode = 0;
    bool anyHdrDesktopGammaOn = false;
    // CP4 mixed HDR + ACM SDR: any connected display in ACM SDR, and under the guard the HDR displays (bit = live
    // monitor index) whose Windows SDR white level leaves them stock (SDRBoost <= 1.0125).
    bool anyAcmSdr = false;
    uint32_t lowBoostHdrMask = 0;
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

    // Helper reading standing-MHC state under the already-held g_dwmInjectMutex without re-taking it inside g_monitorSettingsMutex.
    auto mhcStandingActiveLocked = [&](int monitorIndex, bool isHdr) -> bool {
        if (!g_mhcStandPtr || g_mhcStandPublished.load() == 0) return false;
        for (const MhcStandWanted& w : g_mhcStandWanted)
            if (w.used && w.stage.monitorIndex == monitorIndex && w.stage.isHdr == isHdr) return true;
        return false;
    };

    // Use cached DXGI monitor info (refreshed on inject and WM_DISPLAYCHANGE)
    const auto& mons = EnumerateDxgiMonitors();

    cfg.numMonitors = static_cast<uint32_t>(std::min(mons.size(), static_cast<size_t>(MAX_DWM_HOOK_MONITORS)));

    // The conv hints and the starfield's panel facts (AUTO) first, outside g_monitorSettingsMutex (panel facts come from
    // memory; only the conv-tune cache file is stamped on a change or every 60 s).
    uint32_t convHints[MAX_DWM_HOOK_MONITORS] = {};
    FaldStarPanelFacts starFacts[MAX_DWM_HOOK_MONITORS] = {};
    for (uint32_t i = 0; i < cfg.numMonitors; i++)
        if (const HookConvHintMemo* memo = HookConvHintFor(mons[i].left, mons[i].top, mons[i].hdr)) {
            convHints[i] = memo->hint;
            starFacts[i] = memo->starFacts;
        }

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

            DwmHookMonitorExt& mext = v2.ext.mon[i];
            mext.adapterLuidLow = mons[i].adapterLuidLow;
            mext.adapterLuidHigh = mons[i].adapterLuidHigh;
            mext.vidPnSourceId = mons[i].vidPnSourceId;
            mext.vidPnTargetId = mons[i].vidPnTargetId;
            mext.identityValid = mons[i].identityValid ? 1u : 0u;
            mext.linkBpc = mons[i].linkBpc ? mons[i].linkBpc : static_cast<uint32_t>(mons[i].bpc);
            mext.sdrWhiteNits = mons[i].sdrWhiteNits;
            mext.debandStrength = 0.0f;
            mext.warmthMatrix[0] = 1.0f; mext.warmthMatrix[4] = 1.0f; mext.warmthMatrix[8] = 1.0f;
            if (mons[i].acmSdr) anyAcmSdr = true;

            // Match to GUI monitor settings by position
            bool matchedGui = false;
            for (size_t mi = 0; mi < g_gui.monitors.size() && mi < g_gui.monitorSettings.size(); mi++) {
                MONITORINFO info = { sizeof(info) };
                if (GetMonitorInfo(g_gui.monitors[mi], &info)) {
                    if (info.rcMonitor.left == mc.left && info.rcMonitor.top == static_cast<int32_t>(mc.top)) {
                        matchedGui = true;
                        if (mons[i].hdr && mi < 32 && mons[i].sdrWhiteNits <= 81.0f) lowBoostHdrMask |= 1u << mi;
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
                        // Starfield AUTO is resolved HERE, from the panel file the hook holds for the mode the monitor is
                        // in: the tail carries the values in effect and the DLL knows nothing of AUTO (same layout). The
                        // overlay does the same in FaldRunPasses.
                        FaldStarfieldSettings st = fs.star;
                        if (st.autoTune) {
                            const FaldStarResolved res = FaldStarfieldResolve(starFacts[i]);
                            st.areaLo = res.areaLo; st.areaHi = res.areaHi;
                            st.reach = res.reach; st.evenReach = res.evenReach; st.keepNits = res.keepNits;
                        }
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
                        // Selective iFlip / VRR policy flags for this monitor (CP3):
                        // NEEDS_COMPOSITION is set iff this monitor currently requires DWM hook shading
                        // (3D LUT, HDR tone map, FALD, live MHC preview, or standing MHC stage).
                        // Monitors with NEEDS_COMPOSITION==0 (or VRR_PASSTHROUGH==1) get native hardware
                        // Independent Flip / G-SYNC VRR when DWM_HOOK_GLOBAL_SELECTIVE_IFLIP is enabled.
                        const bool lutActiveHere = !(cfg.lutOffMask & (1u << i)) &&
                            !((mc.isHdr ? g_gui.monitorSettings[mi].hdrPath : g_gui.monitorSettings[mi].sdrPath).empty());
                        const bool tmActiveHere = (mc.isHdr != 0 && mc.tonemapEnabled != 0);
                        const bool faldActiveHere = (DwmHookFaldEnabled(cfg.faldFlags[i]) != 0);
                        const bool mhcActiveHere = held || mhcStandingActiveLocked(static_cast<int>(mi), mc.isHdr != 0);
                        // Suppress CP5 viewing/diagnostic modules on displays held by a live MHC edit or calibration.
                        // Deband only runs on FP16 displays (HDR or ACM SDR), so Legacy SDR never forces composition for it.
                        const bool extraSuppressedHere = calibActive || held;
                        const bool isFp16Here = (mons[i].hdr || mons[i].acmSdr);
                        const bool debandHere = !extraSuppressedHere && debandOn && isFp16Here;
                        const bool warmthHere = !extraSuppressedHere && warmthOn;
                        const int  analysisHere = extraSuppressedHere ? 0 : analysisMode;
                        const bool anyExtraHere = debandHere || warmthHere || (analysisHere > 0);
                        if (debandHere) mext.debandStrength = debandStrength;
                        if (warmthHere) std::memcpy(mext.warmthMatrix, warmthMat, sizeof(warmthMat));
                        if (lutActiveHere || tmActiveHere || faldActiveHere || mhcActiveHere || anyExtraHere)
                            mext.policyFlags |= DWM_HOOK_POLICY_NEEDS_COMPOSITION;
                        // Desktop Gamma counts by the setting AND by what is on screen: a profile whose active
                        // permutation still carries PERM_DG bakes the gamma into scanout even when the setting reads
                        // off (a stale permutation after an INI edit / a failed swap; ReconcileMhcDesktopGammaPerm
                        // puts it right) — arming BoostSDRLuminance on top of it would be the double gamma.
                        {
                            const MHCSettings& hm = g_gui.monitorSettings[mi].hdrMHC;
                            if (hm.desktopGammaEnabled || (hm.enabled && (hm.activePerm & MHCSettings::PERM_DG) != 0))
                                anyHdrDesktopGammaOn = true;
                        }
                        if (vrrPassthroughPolicyOn && IsMonitorVrrPassthrough(mc.left, mc.top))
                            mext.policyFlags |= DWM_HOOK_POLICY_VRR_PASSTHROUGH;
                        if (acmWideResidualOn) mext.policyFlags |= DWM_HOOK_POLICY_ACM_WIDE_RESIDUAL;
                        if (bt2390ChromaOn) mext.policyFlags |= DWM_HOOK_POLICY_BT2390_CHROMA_SCALE;
                        if (debandHere) mext.policyFlags |= DWM_HOOK_POLICY_DEBAND;
                        if (warmthHere) mext.policyFlags |= DWM_HOOK_POLICY_WARMTH;
                        if (analysisHere > 0)
                            mext.policyFlags |= ((static_cast<uint32_t>(analysisHere) << DWM_HOOK_POLICY_ANALYSIS_SHIFT) & DWM_HOOK_POLICY_ANALYSIS_MASK);
                        break;
                    }
                }
            }
            // Fail closed if DXGI saw a display before g_gui.monitors caught up during hotplug.
            if (!matchedGui) mext.policyFlags |= DWM_HOOK_POLICY_NEEDS_COMPOSITION;
        }
    }

    // CP4 SDR Gamma 2.2 (H2 + M1): arm DWM_HOOK_GLOBAL_SDR_GAMMA22_HOOK whenever the user opted in.
    // Already-rendering stock devices are stamped kSdrGammaTagStock by SyncSdrGammaStateForDevice (M1)
    // and never half-splice while MHC Desktop Gamma is active; once Win+Ctrl+Shift+B creates a fresh
    // device, it splices cleanly and ReconcileMhcDesktopGammaPerm() automatically drops PERM_DG (38 -> 36).
    //
    // CP4 live (a DLL that evicts and re-creates the shaders on the next present): the flag is the splice itself, so
    // it follows the live machine (TickCp4LiveStateMachine) — published only once the MHC desktop-gamma variants have
    // stepped aside (Engaging / Active), withdrawn for a revert. A passive DLL (capability < 2: older, or an
    // unverified dwmcore) keeps the rule above unchanged: g_cp4LiveGate is false for it.
    //
    // Mixed HDR + ACM SDR: with any connected display in ACM SDR the flag travels with the guard, and the DLL uses
    // its HDR-only template (2.2 only where SDRBoost > 1.001), which leaves the ACM SDR display's surfaces stock.
    const bool sdrGammaFlag = sdrGamma22Want && (!g_cp4LiveGate.load(std::memory_order_acquire) ||
                                                 g_cp4PublishHook.load(std::memory_order_acquire));
    // Arm-only: whenever the switch is on — also through a calibration, a live edit, the user's pause and Arming,
    // when the flag above is held back — the DLL that attaches installs its CreatePixelShader detour and its live
    // eviction WITHOUT latching. A hook injected during any of those is then ready (capability 2) when the switch
    // may engage, with no re-injection; it used to attach unarmed, and the engage that followed never latched.
    // Not a request to splice anything: the splice still follows DWM_HOOK_GLOBAL_SDR_GAMMA22_HOOK alone. A DLL that
    // predates the bit ignores it (calibration.exit re-injects for that one: desktoplut_ipc_server.cpp).
    if (g_dwmHookSdrGamma22.load()) v2.ext.globalFlags |= DWM_HOOK_GLOBAL_SDR_GAMMA22_ARM_ONLY;
    const bool acmGuard = sdrGamma22Want && anyAcmSdr;
    g_cp4AcmGuardKeepDgMask.store(acmGuard ? lowBoostHdrMask : 0u, std::memory_order_release);
    g_cp4AcmGuard.store(acmGuard, std::memory_order_release);
    // What this publish saw (the switch, a calibration or live edit beginning or ending) against where the machine
    // stands: it catches up on the GUI thread now, not on the watchdog's next tick. Never for users without the
    // switch; one posted tick at most is outstanding.
    {
        const Cp4LiveState s = Cp4LiveStateNow();
        const bool onSide = s == Cp4LiveState::Arming || s == Cp4LiveState::Engaging || s == Cp4LiveState::Active;
        if ((g_dwmHookSdrGamma22.load() || s != Cp4LiveState::Off) && sdrGamma22Want != onSide &&
            s != Cp4LiveState::Stranded)
            RequestCp4LiveTick();
    }
    if (sdrGammaFlag) {
        v2.ext.globalFlags |= DWM_HOOK_GLOBAL_SDR_GAMMA22_HOOK;
        if (acmGuard) v2.ext.globalFlags |= DWM_HOOK_GLOBAL_SDR_GAMMA22_ACM_GUARD;
        if (anyHdrDesktopGammaOn && !IsDwmSdrGammaSplicedForCurrentDwm()) {
            static std::atomic<bool> s_loggedDgHandoff{ false };
            if (!s_loggedDgHandoff.exchange(true)) {
                std::cout << "DWM Hook: SDR Gamma 2.2 hook armed (MHC Desktop Gamma will step aside automatically after driver reset splices the new D3D11 device)" << std::endl;
            }
        }
    }

    // FALD panel files & hot 3D LUTs delivered live: generations each monitor is to hold, per mode (0 = staged).
    for (uint32_t i = 0; i < cfg.numMonitors; i++) {
        for (const HookFaldPanel& e : g_hookFaldPanels)
            if (e.left == cfg.monitors[i].left && e.top == cfg.monitors[i].top)
                ex.tail.fald[i].panelGen[e.hdr ? 1 : 0] = FaldPanelTrackPublishedGen(e.track);
        for (const HookLiveLut& e : g_hookLiveLuts)
            if (e.left == cfg.monitors[i].left && e.top == cfg.monitors[i].top)
                v2.ext.mon[i].lutGen[e.hdr ? 1 : 0] = e.gen;
    }

    // The FALD service thread is parked while no monitor has the layer on: bring it up (its per-monitor events) before
    // the DLL can read a config that switches the layer on. A monitor in VRR passthrough does not count (V2 policy).
    SetFaldKickerWanted(DwmHookConfigWantsFaldKicker(v2));

    // Which monitors this config has in VRR passthrough. A change wakes the service thread at once: it takes its kick
    // window off a monitor that entered passthrough without waiting for its next tick or its idle timeout, and waits
    // on a monitor's SETTLE event again when it leaves.
    static_assert(MAX_DWM_HOOK_MONITORS <= 32, "s_lastVrrPassthroughMask holds one bit per hook monitor");
    uint32_t vrrPassthroughMask = 0;
    for (uint32_t i = 0; i < cfg.numMonitors; i++)
        if (v2.ext.mon[i].policyFlags & DWM_HOOK_POLICY_VRR_PASSTHROUGH) vrrPassthroughMask |= 1u << i;
    if (vrrPassthroughMask != s_lastVrrPassthroughMask && g_faldKickThread && g_faldKickWake)
        SetEvent(g_faldKickWake);

    // Seqlock write: odd version = write in progress, even = complete.
    // Reader rejects odd versions and mismatched pre/post-copy versions.
    *reinterpret_cast<volatile uint32_t*>(&g_sharedMemPtr->version) = ++g_sharedMemVersion;  // odd = write in progress
    std::atomic_thread_fence(std::memory_order_acq_rel);
    cfg.version = 0;
    const size_t writeBytes = (std::min)(g_sharedMemBytes, sizeof(DwmHookSharedConfigV2));
    memcpy(reinterpret_cast<char*>(g_sharedMemPtr) + sizeof(uint32_t),
           reinterpret_cast<const char*>(&v2) + sizeof(uint32_t),
           writeBytes - sizeof(uint32_t));   // head + tail + V2 ext (as mapped) inside one seqlock write
    std::atomic_thread_fence(std::memory_order_acq_rel);
    *reinterpret_cast<volatile uint32_t*>(&g_sharedMemPtr->version) = ++g_sharedMemVersion;  // even = write complete

    // What the hook renders changed (tonemap on/off, curve, peaks, dither, FALD switches/tuning, hot 3D LUT swap,
    // policy change, HDR flip): make DWM re-compose the whole screen now.
    // A monitor going INTO VRR passthrough is not such a change: the hook stops shading it and the game takes it in
    // independent flip — a full-screen recompose window at that moment is exactly the topmost window that keeps the
    // game composed (G-Sync lost at every game start). So the passthrough bit stays out of the hash, and only a
    // monitor LEAVING passthrough asks for the recomposition (the hook shades it again; a static desktop would show
    // the unshaded picture until something moved). Everything else in the config still counts, and the recompose
    // window itself keeps off monitors in passthrough (gui.cpp FaldRecomposeTick).
    {
        DwmHookSharedConfigV2 render = v2;   // zero-initialised: padding is deterministic
        render.ex.head.hostPid = 0;
        render.ex.head.lutReloadFlag = 0;
        render.ex.head.beaconActive = 0;
        render.ex.head.beaconGeneration = 0;
        for (uint32_t i = 0; i < MAX_DWM_HOOK_MONITORS; i++) {
            render.ex.head.monitors[i].beaconColorId = 0;
            render.ext.mon[i].policyFlags &= ~static_cast<uint32_t>(DWM_HOOK_POLICY_VRR_PASSTHROUGH);
        }
        uint64_t h = 1469598103934665603ull;   // FNV-1a
        const unsigned char* p = reinterpret_cast<const unsigned char*>(&render);
        for (size_t i = 0; i < sizeof(render); i++) { h ^= p[i]; h *= 1099511628211ull; }
        const bool hadPrevious = (s_lastRenderHash != 0);
        const bool renderChanged = hadPrevious && h != s_lastRenderHash;
        const bool leftPassthrough = hadPrevious && (s_lastVrrPassthroughMask & ~vrrPassthroughMask) != 0u;
        if (renderChanged || leftPassthrough) RequestFaldFullRecompose();
        s_lastRenderHash = h;
        s_lastVrrPassthroughMask = vrrPassthroughMask;
    }
}

void CloseDwmHookSharedMemory()
{
    std::lock_guard<std::recursive_mutex> lock(g_dwmInjectMutex);
    StopFaldSettleKicker();   // (its thread never takes g_dwmInjectMutex)
    ResetHookFaldPanels();    // the live deliveries' sections (the DLL that read them is gone or going)
    ResetHookLiveLuts();      // hot 3D LUT delivery sections
    s_lastRenderHash = 0;     // the next mapping is a new hook: its first publish compares with nothing
    s_lastVrrPassthroughMask = 0;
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
    std::unique_lock<std::recursive_mutex> lock(g_dwmInjectMutex, std::try_to_lock);
    if (!lock.owns_lock()) return 0u;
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
    if (g_sharedMemBytes < sizeof(DwmHookSharedConfigEx)) return no(L"shared memory without the tuning tail");
    if (!g_injectedSetValid) return no(L"the hook's staging set is unknown");
    if (!IsDwmHookActive()) return no(L"the hook is not resident");
    if (!DwmHookFaldPanelLiveSupported()) return no(L"the resident DLL predates live panel delivery");
    return true;
}

bool DwmHookLutLiveSupported()
{
    return OpenDllObjectTrusted(DWM_HOOK_LUT_LIVE_EVENT);
}

bool DeliverDwmHookLutLive(int left, int top, bool hdr, const std::wstring& path,
                           std::wstring* why, uint32_t* genOut)
{
    if (genOut) *genOut = 0;
    auto no = [why](const std::wstring& w) { if (why) *why = w; return false; };

    // Parse AND validate 3D LUT values outside g_dwmInjectMutex before creating any shared section.
    std::vector<float> lutFloats;
    int lutSize = 0;
    if (!path.empty()) {
        if (!LoadLUT(path, lutFloats, lutSize))
            return no(L"3D LUT could not be parsed: " + path);
        if (lutSize < (int)DLUT_BIN_MIN_SIZE || lutSize > (int)DLUT_BIN_MAX_SIZE)
            return no(L"3D LUT size out of range");
        const size_t expectedFloats = (size_t)lutSize * lutSize * lutSize * 4u;
        if (lutFloats.size() != expectedFloats)
            return no(L"3D LUT payload size mismatch");
        const size_t entries = expectedFloats / 4u;
        for (size_t i = 0; i < entries; i++) {
            const float* e = &lutFloats[i * 4u];
            if (!std::isfinite(e[0]) || !std::isfinite(e[1]) || !std::isfinite(e[2]) ||
                e[0] < -1e6f || e[0] > 1e6f || e[1] < -1e6f || e[1] > 1e6f || e[2] < -1e6f || e[2] > 1e6f ||
                e[3] != 1.0f) {
                return no(L"3D LUT contains invalid or non-finite values");
            }
        }
    }

    std::lock_guard<std::recursive_mutex> lock(g_dwmInjectMutex);
    if (!g_sharedMemPtr) return no(L"no shared memory");
    if (g_sharedMemBytes < sizeof(DwmHookSharedConfigV2)) return no(L"shared memory without V2 ext");
    if (!g_injectedSetValid) return no(L"the hook's staging set is unknown");
    if (!IsDwmHookActive()) return no(L"the hook is not resident");
    if (!DwmHookLutLiveSupported()) return no(L"the resident DLL predates live 3D LUT delivery");
    // A hook that attached with nothing to draw (per-surface SDR gamma only) left its composition patches out
    // (DWM_HOOK_CAP_COMPOSITION_PATCHES): a cube handed to it live would be drawn on composed windows only, and every
    // full-monitor window would bypass it. Refused, so that the caller's re-injection installs them. A cube CLEARED
    // needs none and still goes live.
    if (!path.empty() && !DwmHookHasCompositionPatches())
        return no(L"the resident hook attached without its composition patches");

    const uint32_t payloadBytes = path.empty() ? 0u : static_cast<uint32_t>(DlutBinPayloadBytes((uint32_t)lutSize));
    const size_t totalBytes = sizeof(DwmHookLutBlob) + payloadBytes;
    if (totalBytes > DWM_HOOK_LUT_MAX_BYTES) return no(L"3D LUT exceeds maximum live-delivery size");

    HANDLE hSec = nullptr;
    void* view = nullptr;
    uint32_t gen = 0;
    for (int attempt = 0; attempt < 3 && !view; attempt++) {
        gen = ++g_liveLutGenCounter;
        if (gen == 0) gen = ++g_liveLutGenCounter;
        wchar_t secName[128];
        swprintf_s(secName, DWM_HOOK_LUT_BLOB_NAME_FMT, (unsigned long)GetCurrentProcessId(), (unsigned long)gen);
        bool existed = false;
        hSec = CreateHookObject(DwmHookObjectKind::SectionShared, L"Hot 3D LUT blob", [&](SECURITY_ATTRIBUTES* sa) {
            return CreateFileMappingW(INVALID_HANDLE_VALUE, sa, PAGE_READWRITE, 0, static_cast<DWORD>(totalBytes), secName);
        }, &existed);
        if (!hSec) return no(L"failed to create hot 3D LUT section: " + GetLastErrorString());
        if (existed) {
            // Never write into a pre-existing section: advance generation and create a fresh one.
            CloseHandle(hSec);
            hSec = nullptr;
            continue;
        }
        view = MapViewOfFile(hSec, FILE_MAP_WRITE, 0, 0, totalBytes);
        if (!view) {
            CloseHandle(hSec);
            hSec = nullptr;
            return no(L"failed to map hot 3D LUT section: " + GetLastErrorString());
        }
    }
    if (!view) return no(L"no free hot 3D LUT section name");

    DwmHookLutBlob* blob = static_cast<DwmHookLutBlob*>(view);
    std::memset(blob, 0, sizeof(DwmHookLutBlob));
    blob->magic = DWM_HOOK_LUT_BLOB_MAGIC;
    blob->headerBytes = sizeof(DwmHookLutBlob);
    blob->gen = gen;
    blob->left = left;
    blob->top = top;
    blob->isHdr = hdr ? 1u : 0u;
    blob->lutSize = path.empty() ? 0u : static_cast<uint32_t>(lutSize);
    blob->payloadBytes = payloadBytes;
    if (payloadBytes > 0) {
        std::memcpy(reinterpret_cast<unsigned char*>(view) + sizeof(DwmHookLutBlob), lutFloats.data(), payloadBytes);
    }
    std::atomic_thread_fence(std::memory_order_release);

    const std::wstring prevPath = GetInjectedLutPath(left, top, hdr);
    HookLiveLut& entry = HookLiveLutAt(left, top, hdr);
    HANDLE oldSec = entry.section;
    DwmHookLutBlob* oldView = entry.view;
    entry.section = hSec;
    entry.view = blob;
    entry.gen = gen;
    entry.sentGen = gen;
    entry.verdict = DWM_HOOK_LUT_ACK_NONE;
    if (!entry.pending) entry.prevPath = prevPath;   // keep last confirmed path if superseding an unacked swap
    entry.sentPath = path;
    entry.pending = true;
    entry.polls = 0;
    entry.fallbackOwed = false;

    // Optimistically record in injected staging set while awaiting ack so ReconcileLiveLayers does not race-reinject.
    // Reverted automatically by CheckDwmHookLutVerdicts() on REFUSED or timeout.
    SetInjectedLutPath(left, top, hdr, path);

    // Publish the new generation inside the config seqlock (triggers DWM recompose via render-hash change).
    UpdateDwmHookSharedConfigLocked();

    // Release superseded section AFTER publishing the new generation.
    if (oldView) UnmapViewOfFile(oldView);
    if (oldSec) CloseHandle(oldSec);

    if (genOut) *genOut = gen;
    std::wcout << L"[DWM Hook] Sent 3D LUT live for (" << left << L"," << top << L") "
               << (hdr ? L"HDR" : L"SDR") << L" (gen=" << gen << L", size=" << lutSize << L", awaiting ack)" << std::endl;
    return true;
}

void CheckDwmHookLutVerdicts(bool watchdogTick, std::vector<DwmHookLutNotice>* notices, bool* wantRecompose)
{
    std::unique_lock<std::recursive_mutex> lock(g_dwmInjectMutex, std::try_to_lock);
    if (!lock.owns_lock()) return;
    if (wantRecompose) *wantRecompose = false;
    if (g_hookLiveLuts.empty()) return;

    // A missing answer counts towards the timeout only on a watchdog tick on which the hook can be expected to present
    // (the same rule as the FALD panel deliveries): never while the displays are off or the session is occluded.
    const bool presentsDue = watchdogTick && !DisplayOffOrOccluded();
    // In effect, not the switch alone: where the DLL's selective-iFlip hooks are missing, the hook presents on a
    // "passthrough" monitor too, and an unanswered delivery there does count (and is recomposed for).
    const bool selectiveIFlip = presentsDue && IsDwmHookSelectiveIFlipEffective();
    bool republish = false;

    for (HookLiveLut& e : g_hookLiveLuts) {
        if (!e.pending) continue;
        // The DLL writes ackStatus, then ackGen (two volatile words, no seqlock): the status counts only when the
        // generation read before AND after it is this delivery's.
        uint32_t ackGen = 0, ackStatus = DWM_HOOK_LUT_ACK_NONE;
        if (e.view) {
            const volatile DwmHookLutBlob* v = e.view;
            const uint32_t g1 = v->ackGen;
            std::atomic_thread_fence(std::memory_order_acquire);
            const uint32_t st = v->ackStatus;
            std::atomic_thread_fence(std::memory_order_acquire);
            const uint32_t g2 = v->ackGen;
            if (g1 == g2) { ackGen = g1; ackStatus = st; }
        }
        if (ackGen == e.gen && (ackStatus == DWM_HOOK_LUT_ACK_APPLIED || ackStatus == DWM_HOOK_LUT_ACK_CLEARED)) {
            e.pending = false;
            e.polls = 0;
            e.verdict = ackStatus;
            e.prevPath = e.sentPath;
            CloseHookLiveLutSection(e);
            std::wcout << L"[DWM Hook] 3D LUT live delivery confirmed for (" << e.left << L"," << e.top << L") "
                       << (e.hdr ? L"HDR" : L"SDR") << L" (gen=" << e.gen
                       << (ackStatus == DWM_HOOK_LUT_ACK_CLEARED ? L", cleared)" : L", applied)") << std::endl;
            if (notices) {
                DwmHookLutNotice n;
                n.kind = DwmHookLutNotice::Kind::Confirmed;
                n.left = e.left; n.top = e.top; n.hdr = e.hdr;
                n.cleared = (ackStatus == DWM_HOOK_LUT_ACK_CLEARED);
                n.gen = e.gen;
                n.path = e.sentPath;
                notices->push_back(std::move(n));
            }
            continue;
        }
        if (ackGen == e.gen && ackStatus == DWM_HOOK_LUT_ACK_REFUSED) {
            e.pending = false;
            e.polls = 0;
            e.verdict = DWM_HOOK_LUT_ACK_REFUSED;
            e.fallbackOwed = true;
            SetInjectedLutPath(e.left, e.top, e.hdr, e.prevPath);
            CloseHookLiveLutSection(e);
            std::wcout << L"[DWM Hook] 3D LUT live delivery REFUSED by hook for (" << e.left << L"," << e.top
                       << L") " << (e.hdr ? L"HDR" : L"SDR") << L" (gen=" << e.gen << L") — scheduling re-inject" << std::endl;
            if (notices) {
                DwmHookLutNotice n;
                n.kind = DwmHookLutNotice::Kind::Failed;
                n.left = e.left; n.top = e.top; n.hdr = e.hdr; n.gen = e.gen;
                n.path = e.sentPath;
                n.prevPath = e.prevPath;
                n.text = L"Live 3D LUT delivery was refused by the DWM hook; re-injecting";
                notices->push_back(std::move(n));
            }
            continue;
        }
        if (!presentsDue) continue;
        // Still unanswered on a tick with presents due. Does the hook draw this delivery on that display at all right
        // now? Not while the display is in the other mode (an HDR cube sent to a display now in SDR is held, not
        // drawn: its answer comes when the mode returns), not while a whitelisted game owns the monitor in VRR
        // passthrough (the hook presents nothing there), and not while the display is gone from the desktop. None of
        // those is the hook failing to answer: the delivery stays pending, uncounted, and nothing is recomposed for it
        // (a recompose window over a passthrough monitor would drop G-Sync).
        bool drawnHere = false;
        for (const DxgiMonInfo& m : EnumerateDxgiMonitors()) {
            if (m.left != e.left || m.top != e.top) continue;
            drawnHere = (m.hdr == e.hdr);
            break;
        }
        if (drawnHere && selectiveIFlip && IsMonitorVrrPassthrough(e.left, e.top)) drawnHere = false;
        if (!drawnHere) continue;

        e.polls++;
        if (wantRecompose) *wantRecompose = true;
        if (e.polls >= kFaldPanelAckTicks) {
            const uint32_t timedOutGen = e.gen;
            e.pending = false;
            e.polls = 0;
            e.verdict = DWM_HOOK_LUT_ACK_REFUSED;   // (DwmHookLutAckStatus: the host gave up on it)
            e.fallbackOwed = true;
            // Withdraw the generation: the config no longer asks the hook for it, so a DLL that wakes up later cannot
            // apply a cube the host has already written off (and reverted the injected set for).
            e.gen = 0;
            republish = true;
            SetInjectedLutPath(e.left, e.top, e.hdr, e.prevPath);
            CloseHookLiveLutSection(e);
            std::wcout << L"[DWM Hook] 3D LUT live delivery timed out without ack for (" << e.left << L"," << e.top
                       << L") " << (e.hdr ? L"HDR" : L"SDR") << L" (gen=" << timedOutGen << L") — scheduling re-inject" << std::endl;
            if (notices) {
                DwmHookLutNotice n;
                n.kind = DwmHookLutNotice::Kind::Failed;
                n.left = e.left; n.top = e.top; n.hdr = e.hdr; n.gen = timedOutGen;
                n.path = e.sentPath;
                n.prevPath = e.prevPath;
                n.text = L"Live 3D LUT delivery was not acknowledged by the DWM hook; re-injecting";
                notices->push_back(std::move(n));
            }
        }
    }
    if (republish) UpdateDwmHookSharedConfigLocked();   // (g_dwmInjectMutex is held; it takes g_monitorSettingsMutex)
}

bool DwmHookLutVerdictPending() {
    std::unique_lock<std::recursive_mutex> lock(g_dwmInjectMutex, std::try_to_lock);
    if (!lock.owns_lock()) return true;   // cannot tell now (an injection holds the lock): keep polling
    for (const HookLiveLut& e : g_hookLiveLuts) if (e.pending) return true;
    return false;
}

uint32_t DwmHookLutAckStatus(int left, int top, bool hdr, uint32_t gen) {
    if (gen == 0) return DWM_HOOK_LUT_ACK_NONE;
    std::unique_lock<std::recursive_mutex> lock(g_dwmInjectMutex, std::try_to_lock);
    if (!lock.owns_lock()) return DWM_HOOK_LUT_ACK_NONE;   // never wait here: the caller polls
    for (const HookLiveLut& e : g_hookLiveLuts) {
        if (e.left != left || e.top != top || e.hdr != hdr) continue;
        if (e.sentGen != gen) {
            // A later delivery to the same display and mode replaced this one before it was answered: the hook is
            // asked for that one now, so this generation will never be acknowledged.
            return e.sentGen > gen ? DWM_HOOK_LUT_ACK_REFUSED : DWM_HOOK_LUT_ACK_NONE;
        }
        if (!e.pending) return e.verdict;   // folded in already (the section is closed): APPLIED / CLEARED / REFUSED
        // Pending: read the DLL's answer directly, so a pipe worker need not wait for the GUI thread's next verdict
        // poll. Read-only here — folding it in (the notice, the injected set) stays CheckDwmHookLutVerdicts' job.
        if (!e.view) return DWM_HOOK_LUT_ACK_NONE;
        const volatile DwmHookLutBlob* v = e.view;
        const uint32_t g1 = v->ackGen;
        std::atomic_thread_fence(std::memory_order_acquire);
        const uint32_t st = v->ackStatus;
        std::atomic_thread_fence(std::memory_order_acquire);
        const uint32_t g2 = v->ackGen;
        if (g1 != g2 || g1 != gen) return DWM_HOOK_LUT_ACK_NONE;
        return (st == DWM_HOOK_LUT_ACK_APPLIED || st == DWM_HOOK_LUT_ACK_CLEARED || st == DWM_HOOK_LUT_ACK_REFUSED)
                   ? st : DWM_HOOK_LUT_ACK_NONE;
    }
    // No delivery is tracked there. One that was sent before the hook's shared memory was last torn down (a stop or
    // a re-injection) died with it; anything else was never sent.
    return gen <= g_liveLutTornDownGen ? DWM_HOOK_LUT_ACK_REFUSED : DWM_HOOK_LUT_ACK_NONE;
}

bool AbandonDwmHookLutDelivery(int left, int top, bool hdr, uint32_t gen) {
    if (gen == 0) return false;
    std::lock_guard<std::recursive_mutex> lock(g_dwmInjectMutex);
    for (HookLiveLut& e : g_hookLiveLuts) {
        if (e.left != left || e.top != top || e.hdr != hdr || e.sentGen != gen) continue;
        if (e.pending) {
            // The answer may have landed between the caller's last look and now: an applied delivery is not abandoned.
            if (e.view) {
                const volatile DwmHookLutBlob* v = e.view;
                const uint32_t g1 = v->ackGen;
                std::atomic_thread_fence(std::memory_order_acquire);
                const uint32_t st = v->ackStatus;
                std::atomic_thread_fence(std::memory_order_acquire);
                const uint32_t g2 = v->ackGen;
                if (g1 == g2 && g1 == gen && (st == DWM_HOOK_LUT_ACK_APPLIED || st == DWM_HOOK_LUT_ACK_CLEARED))
                    return false;   // (CheckDwmHookLutVerdicts folds it in on its next poll)
            }
            e.pending = false;
            e.polls = 0;
            e.verdict = DWM_HOOK_LUT_ACK_REFUSED;
            e.fallbackOwed = false;   // the caller's re-injection is the fallback
            e.gen = 0;                // withdrawn (the caller's Stop closes the shared memory; no republish needed)
            SetInjectedLutPath(e.left, e.top, e.hdr, e.prevPath);
            CloseHookLiveLutSection(e);
            std::wcout << L"[DWM Hook] 3D LUT live delivery given up for (" << e.left << L"," << e.top << L") "
                       << (e.hdr ? L"HDR" : L"SDR") << L" (gen=" << gen << L") — the caller re-injects" << std::endl;
            return true;
        }
        if (e.verdict == DWM_HOOK_LUT_ACK_REFUSED) {
            e.fallbackOwed = false;
            return true;
        }
        return false;   // applied / cleared
    }
    return false;
}

bool DwmHookLutFallbackOwed() {
    std::unique_lock<std::recursive_mutex> lock(g_dwmInjectMutex, std::try_to_lock);
    if (!lock.owns_lock()) return false;
    for (const HookLiveLut& e : g_hookLiveLuts) if (e.fallbackOwed) return true;
    return false;
}

bool TakeDwmHookLutFallback() {
    std::lock_guard<std::recursive_mutex> lock(g_dwmInjectMutex);
    bool any = false;
    for (HookLiveLut& e : g_hookLiveLuts) {
        if (e.fallbackOwed) { e.fallbackOwed = false; any = true; }
    }
    return any;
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
    e.sentInfo = ParseHookFaldPanelInfo(bytes.data(), bytes.size());
    e.infoEpoch = ++g_faldPanelInfoEpoch;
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
        // As for a cube (DeliverDwmHookLutLive): a hook without its composition patches gets its first panel file by
        // re-injection, which installs them. (A hook that already holds a panel file attached with them: the
        // re-export watcher's deliveries are not asked.)
        if (!DwmHookHasCompositionPatches()) {
            w = L"the resident hook attached without its composition patches";
            return fail();
        }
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
        // Keep baseInfo / heldInfo: the DLL still holds that file if a later delivery fails back to it.
        e->sentInfo = e->heldInfo;
        e->infoEpoch = ++g_faldPanelInfoEpoch;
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
    std::unique_lock<std::recursive_mutex> lock(g_dwmInjectMutex, std::try_to_lock);
    if (!lock.owns_lock() || !g_sharedMemPtr) return;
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
            e.heldInfo = e.sentInfo;
            n.kind = DwmHookFaldPanelNotice::Kind::LoadedIdle;
            break;
        case FaldPanelStep::Applied:
            e.baseInfo = e.sentInfo;
            e.heldInfo = e.sentInfo;
            n.kind = DwmHookFaldPanelNotice::Kind::Loaded;
            break;
        case FaldPanelStep::Failed: {
            // The hook holds what its verdict says, not the file sent: the staging set says so too, until the fallback.
            // BUILD_FAILED falls back to track.basePath (the last staged or APPLIED file), not an unbuilt INGESTED file.
            SetInjectedFaldPath(e.left, e.top, e.hdr, e.track.heldPath);
            if (e.track.verdict == DWM_HOOK_FALD_PANEL_ACK_BUILD_FAILED) e.heldInfo = e.baseInfo;
            e.sentInfo = e.heldInfo;
            e.infoEpoch = ++g_faldPanelInfoEpoch;
            e.epoch = ++g_faldPanelEpoch;
            // Republish so AUTO starfield facts revert to the file the DLL actually holds (and NO_ACK withdraws gen).
            republish = true;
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
    std::unique_lock<std::recursive_mutex> lock(g_dwmInjectMutex, std::try_to_lock);
    if (!lock.owns_lock()) return true;   // contended with background inject -> keep timer armed
    for (const HookFaldPanel& e : g_hookFaldPanels)
        if (!e.track.final && e.track.gen != 0) return true;
    return false;
}

bool DwmHookFaldPanelFallbackOwed()
{
    std::unique_lock<std::recursive_mutex> lock(g_dwmInjectMutex, std::try_to_lock);
    if (!lock.owns_lock()) return false;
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
    if (const DWORD found = FindCurrentSessionDwmPid(); found != 0) return found;
    const auto pids = FindProcessesByName(L"dwm.exe");
    return pids.empty() ? 0 : pids[0];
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
    g_anyDxgiMonitorFp16Known.store(false, std::memory_order_release);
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

#ifdef _CONSOLE
// Test seams for DesktopLUT.Tests.exe (compiled only into the console test exe, never into DesktopLUT.exe):
// exercise HookFaldPanel's host-wide infoEpoch across re-injections and baseInfo/heldInfo/sentInfo transitions.
void DwmHookTestResetPanels() {
    std::lock_guard<std::recursive_mutex> lock(g_dwmInjectMutex);
    ResetHookFaldPanels();
}
void DwmHookTestStagePanelBytes(int left, int top, bool hdr, const std::wstring& path, const void* data, size_t bytes) {
    std::lock_guard<std::recursive_mutex> lock(g_dwmInjectMutex);
    HookFaldPanel& held = HookFaldPanelAt(left, top, hdr);
    held.track.Stage(path);
    held.wantPath = path;
    held.wantHashValid = true;
    held.wantHash = FaldPanelContentHash(data, bytes);
    held.baseInfo = ParseHookFaldPanelInfo(data, bytes);
    held.heldInfo = held.baseInfo;
    held.sentInfo = held.baseInfo;
    held.infoEpoch = ++g_faldPanelInfoEpoch;
}
void DwmHookTestSendPanelBytes(int left, int top, bool hdr, const std::wstring& path, uint32_t gen, const void* data, size_t bytes) {
    std::lock_guard<std::recursive_mutex> lock(g_dwmInjectMutex);
    HookFaldPanel& e = HookFaldPanelAt(left, top, hdr);
    e.track.Sent(path, gen);
    e.wantPath = path;
    e.wantHashValid = true;
    e.wantHash = FaldPanelContentHash(data, bytes);
    e.sentInfo = ParseHookFaldPanelInfo(data, bytes);
    e.infoEpoch = ++g_faldPanelInfoEpoch;
}
void DwmHookTestStepPanelVerdict(int left, int top, bool hdr, uint32_t ackGen, uint32_t ackStatus) {
    std::lock_guard<std::recursive_mutex> lock(g_dwmInjectMutex);
    HookFaldPanel* ep = FindHookFaldPanel(left, top, hdr);
    if (!ep) return;
    HookFaldPanel& e = *ep;
    const FaldPanelStep step = FaldPanelTrackStep(e.track, ackGen, ackStatus, true, 10);
    if (step == FaldPanelStep::Ingested) {
        e.heldInfo = e.sentInfo;
    } else if (step == FaldPanelStep::Applied) {
        e.baseInfo = e.sentInfo;
        e.heldInfo = e.sentInfo;
    } else if (step == FaldPanelStep::Failed) {
        if (e.track.verdict == DWM_HOOK_FALD_PANEL_ACK_BUILD_FAILED) e.heldInfo = e.baseInfo;
        e.sentInfo = e.heldInfo;
        e.infoEpoch = ++g_faldPanelInfoEpoch;
    }
}
FaldStarPanelFacts DwmHookTestMemoStarFacts(int left, int top, bool hdr) {
    std::lock_guard<std::recursive_mutex> lock(g_dwmInjectMutex);
    const HookConvHintMemo* memo = HookConvHintFor(left, top, hdr);
    return memo ? memo->starFacts : FaldStarPanelFacts{};
}
#endif
