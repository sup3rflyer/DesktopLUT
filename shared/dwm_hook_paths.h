// DesktopLUT - dwm_hook_paths.h
// Where the DWM hook's files live. One layout for the host (src/dwm_inject.cpp, src/dwm_hook_staging.cpp) and the DLL
// (dwm_hook/hook_log.h). Header-only, no allocation: the DLL uses it under the loader lock.
//
//   %ProgramData%\DesktopLUT\              the hook folder. Created by the elevated host with a protected DACL
//                                          (shared/dwm_hook_security.h): SYSTEM + Administrators full, the Window
//                                          Manager group (every session's dwm.exe) read + execute, nobody else.
//     DwmHook.dll                          the staged DLL dwm.exe loads (LoadLibraryW of this path)
//     DesktopLUT_HookLevel.flag            optional bisect override, written by an administrator by hand
//     luts\                                one injection's input, wiped right after it (the DLL reads it in DllMain):
//       <left>_<top>[_hdr].cube            the canonical cubes
//       fald\<left>_<top>[_hdr].bin        FALD panel files (DWM_HOOK_FALD_SUBDIR)
//       monitors.dat, host.pid             DXGI monitor list, host pid (+ liveness-mutex line)
//     hook\                                the only place dwm.exe may write (Window Manager group: modify):
//       DesktopLUT_dwmhook.log             the hook's log (<= 20 MB)
//       DesktopLUT_hook_routing_<pid>.dat  twin routing pins (the host rewrites it too)
//       DesktopLUT_fald_conv_tune.txt      the FALD conv auto-tune cache
//       DesktopLUT_hook_fald_dump.txt      the FALD dump trigger (an administrator writes it; the DLL consumes it)
//
// The DLL never computes %ProgramData%: it takes the folder its own module was loaded from (GetModuleFileNameW), so
// everything it reads or writes moves with the DLL and cannot be pointed elsewhere by its environment.
// Up to 3.0.0 everything here lived in %SystemRoot%\Temp, a directory every local user can create files in, with NULL
// DACLs: the host deletes what an older version left there (DwmHookLegacyTempName).

#pragma once
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

#define DWM_HOOK_DIR_NAME_W            L"DesktopLUT"                  // under %ProgramData%
#define DWM_HOOK_DLL_NAME_W            L"DwmHook.dll"
#define DWM_HOOK_STAGE_SUBDIR_W        L"luts"
#define DWM_HOOK_STAGE_SUBDIR_A        "luts"
#define DWM_HOOK_WRITE_SUBDIR_W        L"hook"
#define DWM_HOOK_WRITE_SUBDIR_A        "hook"
#define DWM_HOOK_LEVEL_FLAG_A          "DesktopLUT_HookLevel.flag"    // root
#define DWM_HOOK_MONITORS_FILE_A       "monitors.dat"                 // luts
#define DWM_HOOK_MONITORS_FILE_W       L"monitors.dat"
#define DWM_HOOK_HOST_PID_FILE_A       "host.pid"                     // luts
#define DWM_HOOK_HOST_PID_FILE_W       L"host.pid"
#define DWM_HOOK_LOG_FILE_A            "DesktopLUT_dwmhook.log"       // hook
#define DWM_HOOK_LOG_FILE_W            L"DesktopLUT_dwmhook.log"
#define DWM_HOOK_CONV_TUNE_FILE_A      "DesktopLUT_fald_conv_tune.txt"   // hook
#define DWM_HOOK_FALD_DUMP_TRIGGER_A   "DesktopLUT_hook_fald_dump.txt"   // hook
#define DWM_HOOK_ROUTING_NAME_FMT_A    "DesktopLUT_hook_routing_%lu.dat" // hook; %lu = the dwm.exe pid
#define DWM_HOOK_ROUTING_NAME_FMT_W    L"DesktopLUT_hook_routing_%lu.dat"

// "<dir>\<name>" into out. False (out = "") when it does not fit or a part is empty.
inline bool DwmHookJoinA(char* out, size_t cb, const char* dir, const char* name)
{
    if (!out || cb == 0) return false;
    out[0] = '\0';
    if (!dir || !name || !dir[0] || !name[0]) return false;
    const int n = snprintf(out, cb, "%s\\%s", dir, name);
    if (n <= 0 || (size_t)n >= cb) { out[0] = '\0'; return false; }
    return true;
}

// The DLL's folders, from the full path of its own module ("C:\ProgramData\DesktopLUT\DwmHook.dll"): the root is the
// module's directory. False (all "") for a path without a directory.
struct DwmHookDllDirs {
    char root[260];
    char stage[260];
    char write[260];
};
inline bool DwmHookDllDirsFromModulePath(const char* modulePath, DwmHookDllDirs* out)
{
    if (!out) return false;
    out->root[0] = out->stage[0] = out->write[0] = '\0';
    if (!modulePath) return false;
    const char* slash = strrchr(modulePath, '\\');
    if (!slash || slash == modulePath) return false;
    const size_t len = (size_t)(slash - modulePath);
    if (len >= sizeof(out->root)) return false;
    memcpy(out->root, modulePath, len);
    out->root[len] = '\0';
    if (!DwmHookJoinA(out->stage, sizeof(out->stage), out->root, DWM_HOOK_STAGE_SUBDIR_A) ||
        !DwmHookJoinA(out->write, sizeof(out->write), out->root, DWM_HOOK_WRITE_SUBDIR_A)) {
        out->root[0] = out->stage[0] = out->write[0] = '\0';
        return false;
    }
    return true;
}

// A name an older DesktopLUT left in %SystemRoot%\Temp: DesktopLUT_<something> (files and the DesktopLUT_luts folder).
// The staged DwmHook.dll there is outside that namespace and is judged by its content (src/dwm_hook_staging.cpp).
inline bool DwmHookLegacyTempName(const wchar_t* name)
{
    if (!name) return false;
    static const wchar_t kPrefix[] = L"DesktopLUT_";
    const size_t n = sizeof(kPrefix) / sizeof(wchar_t) - 1;
    if (_wcsnicmp(name, kPrefix, n) != 0 || name[n] == L'\0') return false;
    for (const wchar_t* p = name; *p; p++)
        if (*p == L'\\' || *p == L'/' || *p == L':') return false;
    return wcscmp(name, L".") != 0 && wcscmp(name, L"..") != 0;
}
