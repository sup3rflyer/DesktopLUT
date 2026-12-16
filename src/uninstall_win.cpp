// DesktopLUT - uninstall_win.cpp
// The system half of "remove everything" (uninstall_win.h): what is on the PC, and the System that takes it back.
// Never run by the tests (they drive uninstall.cpp with fakes): every function here acts on the real machine.

#include "uninstall_win.h"

#include "displayconfig.h"
#include "dwm_etw_monitor.h"
#include "dwm_hook_staging.h"   // the hook folder, the old %SystemRoot%\Temp names, by-handle deletes
#include "dwm_inject.h"
#include "hw_lut_sink.h"
#include "globals.h"
#include "gui.h"
#include "gui_mhc.h"
#include "mhc.h"
#include "processing.h"
#include "settings.h"
#include "types.h"
#include "version.h"
#include "windows_tonemap.h"
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace uninst {

namespace {

std::atomic<bool> g_armed{ false };   // ArmRealRun: DesktopLUT.exe's wWinMain only
std::atomic<bool> g_ran{ false };

Result NotArmed(const Plan& plan) {
    Result r;
    r.steps.assign(plan.steps.size(), StepResult{ Outcome::Failed, kNotArmedNote });
    r.anyFailed = true;
    return r;
}
std::atomic<bool> g_inProgress{ false };

std::wstring SystemColorDir() {
    wchar_t sysDir[MAX_PATH] = {};
    const UINT n = GetSystemDirectoryW(sysDir, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return {};
    return std::wstring(sysDir) + L"\\spool\\drivers\\color\\";
}

std::wstring SystemTempDir() {   // %SystemRoot%\Temp\ (up to 3.0.0: the hook's staging, its log, routing and tune files)
    std::wstring d = SystemTempFolder();
    return d.size() > 6 ? d : std::wstring();   // never a bare "\Temp\"
}

std::wstring UserTempDir() {     // %TEMP%: profiles are written here before InstallColorProfileW copies them
    wchar_t buf[MAX_PATH + 1] = {};
    const DWORD n = GetTempPathW(MAX_PATH + 1, buf);
    return (n == 0 || n > MAX_PATH) ? std::wstring() : std::wstring(buf);
}

bool EqualsI(const std::wstring& a, const std::wstring& b) { return _wcsicmp(a.c_str(), b.c_str()) == 0; }

void AddUnique(std::vector<std::wstring>& v, const std::wstring& s) {
    if (s.empty()) return;
    if (std::none_of(v.begin(), v.end(), [&](const std::wstring& x) { return EqualsI(x, s); })) v.push_back(s);
}

// File names matching `pattern` in `dir` (no recursion). Directories only when `dirs`.
std::vector<std::wstring> List(const std::wstring& dir, const wchar_t* pattern, bool files, bool dirs) {
    std::vector<std::wstring> out;
    if (dir.empty()) return out;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + pattern).c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return out;
    do {
        const std::wstring name = fd.cFileName;
        if (name == L"." || name == L"..") continue;
        const bool isDir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        if (isDir ? dirs : files) out.push_back(name);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    return out;
}

// Deletes a file, or a directory with everything in it. Never follows a link out of it: a reparse point is removed
// itself, not what it points at. By handle all the way down (dwm_hook_staging.h DeleteTreeByPath): each level is
// opened relative to its parent's handle, so a directory swapped for a junction after it was listed is still never
// entered (the old path-based walk checked for a reparse point, then descended by path: a race in a folder every
// user can write, such as %SystemRoot%\Temp). Missing already = done.
bool DeleteTree(const std::wstring& path) {
    const DWORD e = DeleteTreeByPath(path);
    return e == 0 || e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND;
}

// The hook folder (%ProgramData%\DesktopLUT): "" when absent; *ours = it is the folder DesktopLUT makes.
std::wstring HookFolderState(bool* ours) {
    *ours = false;
    const HookFolderLayout layout = HookFolderLayoutUnder(ProgramDataFolder());
    if (layout.root.empty()) return {};
    HookDir parent, root;
    if (OpenPlainDirectory(layout.parent, parent)) return {};
    const std::wstring why = OpenHookFolderAt(parent.get(), DWM_HOOK_DIR_NAME_W, DwmHookFolderKind::ReadOnlyForDwm,
                                              HookFolderPolicy::Product(), /*create=*/false, root);
    if (why == L"not found") return {};
    *ours = why.empty();
    return layout.root;
}

// What the settings record for one display: its profile, every cached variant, the refresh-trim stash, a live
// edit's scanout profile, its identity profiles.
void NamesOf(const MonitorSettings& ms, std::vector<std::wstring>& out) {
    for (const MHCSettings* m : { &ms.sdrMHC, &ms.hdrMHC }) {
        AddUnique(out, m->profileName);
        AddUnique(out, m->previewScanoutName);
        for (int k = 0; k < MHCSettings::PERM_COUNT; k++) AddUnique(out, m->permNames[k]);
        for (const auto& e : m->trimStash) AddUnique(out, e.name);
    }
    if (ms.slot >= 0) {
        AddUnique(out, MhcIdentityProfileName(ms.slot, -1, false));
        AddUnique(out, MhcIdentityProfileName(ms.slot, -1, true));
    }
}

std::wstring DisplayNameOf(const MonitorSettings* ms, const std::wstring& fallback) {
    if (ms && !ms->label.empty()) return ms->label;
    if (!fallback.empty()) return fallback;
    if (ms && !ms->identity.friendlyName.empty()) return ms->identity.friendlyName;
    if (ms && !ms->identity.edidId.empty()) return ms->identity.edidId;
    return L"Display";
}

State Collect(const std::vector<MonitorSettings>& saved, bool inApp) {
    State s;
    s.engineRunning = inApp && g_gui.isRunning;
    s.hookResident = DwmHookMayBeResident();   // also a DLL this process loaded that went inert (no heartbeat)

    std::vector<DisplayInfo> live;
    EnumerateDisplaysForMaxTml(live);
    std::vector<bool> matched(saved.size(), false);
    for (const DisplayInfo& di : live) {
        Display d;
        d.key = di.devicePath;
        d.connected = true;
        bool hdr = false;
        d.hdrOn = GetDisplayHdrState(di, hdr) && hdr;
        d.sdrDefault = QueryDisplayDefaultProfile(di.adapterId, di.sourceId, false);
        d.hdrDefault = QueryDisplayDefaultProfile(di.adapterId, di.sourceId, true);
        for (const std::wstring& n : ListDisplayProfileAssociations(di.adapterId, di.sourceId))
            if (IsOurProfileName(n)) d.listed.push_back(n);
        const MonitorSettings* ms = nullptr;
        for (size_t i = 0; i < saved.size() && !di.devicePath.empty(); i++) {
            if (!matched[i] && EqualsI(saved[i].identity.devicePath, di.devicePath)) {
                ms = &saved[i];
                matched[i] = true;
                break;
            }
        }
        d.name = DisplayNameOf(ms, di.name);
        if (ms) NamesOf(*ms, d.named);
        d.hdrIdentityPeak = ms ? MhcIdentityPeakNits(*ms, true) : EdidHdrPeakNits(di);
        s.displays.push_back(std::move(d));
    }
    for (size_t i = 0; i < saved.size(); i++) {   // remembered, not connected now
        if (matched[i] || saved[i].identity.empty()) continue;
        Display d;
        d.key = !saved[i].identity.devicePath.empty() ? saved[i].identity.devicePath : saved[i].identity.edidId;
        d.connected = false;
        d.name = DisplayNameOf(&saved[i], L"");
        NamesOf(saved[i], d.named);
        s.displays.push_back(std::move(d));
    }

    for (const MonitorSettings& ms : saved) NamesOf(ms, s.knownNames);
    // Identity profiles of displays that could not be identified are keyed by their index.
    const int indices = (int)(std::max)(live.size(), (size_t)8);
    for (int i = 0; i < indices; i++) {
        AddUnique(s.knownNames, MhcIdentityProfileName(-1, i, false));
        AddUnique(s.knownNames, MhcIdentityProfileName(-1, i, true));
    }
    std::vector<std::wstring> ours;
    for (const std::wstring& n : s.knownNames) if (IsOurProfileName(n)) ours.push_back(n);
    s.knownNames.swap(ours);

    for (const std::wstring& n : List(SystemColorDir(), L"DesktopLUT_*.icm", true, false))
        if (IsOurProfileName(n)) s.profileFiles.push_back(n);
    StartupEntriesPresent(s.startupTask, s.runKey);
    s.hookFolder = HookFolderState(&s.hookFolderOurs);
    return s;
}

class WinSystem final : public System {
public:
    explicit WinSystem(bool inApp) : inApp_(inApp) {}

    int StopEngine(std::wstring& err) override {
        if (!inApp_) return 0;   // the command line runs no engine (another instance was made to exit first)
        const bool was = g_gui.isRunning;
        StopProcessing();
        if (g_gui.isRunning) {
            err = L"Processing did not stop";
            return -1;
        }
        return was ? 1 : 0;
    }

    int UnloadHook(std::wstring& err) override {
        // Always: a DLL a crashed run left in dwm.exe is found by its module name, in every dwm.exe. Also deletes the
        // staged DLL, closes the shared memory (dwm_inject.cpp), stops any orphaned diagnostic ETW session, and resets
        // any experimental vendor HW 3D LUTs that this process actually applied (never wipes third-party vendor LUTs).
        CleanupOrphanedDwmEtwSession();
        ResetAllActiveHwLutSinks(false);
        const bool was = DwmHookMayBeResident();
        // SDR gamma 2.2 switched live through the hook: its spliced shaders are evicted before the DLL goes, so
        // remove-everything leaves nothing of DesktopLUT's in dwm.exe's shader cache. In the app StopEngine's
        // StopProcessing already did this (a second call finds nothing spliced and returns at once); the command line
        // has no hook of its own to talk to (the instance it made exit withdrew the switch in its own teardown).
        // 400 ms at most; a miss is not a failure of the removal (the DLL still unloads).
        DisengageCp4LiveSync(g_gui.hwndMain, 400);
        err = UninjectDwmHook(false);
        if (!err.empty()) return -1;
        return was ? 1 : 0;
    }

    // (A DLL that refused to unload has closed its heartbeat: the ejection's own verdict counts too.)
    bool HookResident() override { return DwmHookMayBeResident() || DwmHookLeftLoaded(); }

    int RestoreReportedPeak(const Display& d) override {
        DisplayInfo di;
        HMONITOR hmon = nullptr;
        if (!Find(d, di, &hmon) || !hmon) return 0;
        return ReleaseReportedPeakForUninstall(hmon, di);
    }

    bool Present(const Display& d) override {
        DisplayInfo di;
        return Find(d, di, nullptr);
    }

    std::wstring DefaultProfile(const Display& d, bool hdr) override {
        DisplayInfo di;
        return Find(d, di, nullptr) ? QueryDisplayDefaultProfile(di.adapterId, di.sourceId, hdr) : std::wstring();
    }

    std::vector<std::wstring> ListedProfiles(const Display& d) override {
        DisplayInfo di;
        return Find(d, di, nullptr) ? ListDisplayProfileAssociations(di.adapterId, di.sourceId) : std::vector<std::wstring>();
    }

    bool EngageIdentity(const Display& d, bool hdr, std::wstring& name) override {
        DisplayInfo di;
        if (!Find(d, di, nullptr)) return false;
        const float peak = d.hdrIdentityPeak > 0.0f ? d.hdrIdentityPeak : 1000.0f;
        const MHC2ProfileParams params = BuildIdentityMHC2Params(hdr, peak, d.name + L" (identity)");
        std::vector<uint8_t> data;
        if (!GenerateMHC2Profile(params, data)) return false;
        // Stage inside an admin-only private subdirectory of SystemColorDir() (never user-writable %TEMP%, where a
        // standard user could pre-create or race-replace the fixed filename before elevated InstallMHC2Profile).
        name = hdr ? L"DesktopLUT_Uninstall_HDR_Identity.icm" : L"DesktopLUT_Uninstall_SDR_Identity.icm";
        const std::wstring colorDir = SystemColorDir();
        if (colorDir.empty()) return false;
        HookDir colorParent, stageDir;
        if (OpenPlainDirectory(colorDir, colorParent)) return false;
        const std::wstring stageName = L"DesktopLUT_UninstallTmp_" + std::to_wstring(GetCurrentProcessId());
        DeleteChildAt(colorParent.get(), stageName);
        if (!OpenHookFolderAt(colorParent.get(), stageName, DwmHookFolderKind::ReadOnlyForDwm,
                              HookFolderPolicy::Product(), /*create=*/true, stageDir).empty())
            return false;
        if (WriteNewChildAt(stageDir.get(), name, data.data(), data.size()) != 0) {
            stageDir.Close();
            DeleteChildAt(colorParent.get(), stageName);
            return false;
        }
        const std::wstring tempPath = colorDir + stageName + L"\\" + name;
        const bool ok = InstallMHC2Profile(tempPath, di.adapterId, di.sourceId, hdr);
        DeleteChildAt(stageDir.get(), name);
        stageDir.Close();
        DeleteChildAt(colorParent.get(), stageName);
        return ok;
    }

    bool Disassociate(const Display& d, const std::wstring& name, bool hdr) override {
        DisplayInfo di;
        return Find(d, di, nullptr) && RemoveMHC2ProfileQuiet(name, di.adapterId, di.sourceId, hdr);
    }

    bool ReloadCalibration() override { return TriggerCalibrationLoader(); }

    std::vector<std::wstring> ProfileFiles() override { return List(SystemColorDir(), L"DesktopLUT_*.icm", true, false); }

    bool DeleteProfileFile(const std::wstring& name) override {
        const std::wstring dir = SystemColorDir();
        if (dir.empty() || !IsOurProfileName(name)) return false;
        return DeleteTree(dir + name);
    }

    int DeleteStartup(std::wstring& err) override { return RemoveStartupEntries(err); }

    std::vector<std::wstring> TempFiles() override { return CollectTempFiles(); }

    bool DeleteTempPath(const std::wstring& path) override { return IsOurTempPath(path) && DeleteTree(path); }

    int DeleteHookFolder(std::wstring& err) override {
        // Checked again now (the snapshot is a snapshot): only the folder DesktopLUT makes, then deleted by handle.
        // The UnloadHook step ran first: a DwmHook.dll a dwm.exe still maps cannot be deleted, and that fails here.
        const HookFolderLayout layout = HookFolderLayoutUnder(ProgramDataFolder());
        if (layout.root.empty()) return 0;
        HookDir parent, root;
        if (OpenPlainDirectory(layout.parent, parent)) return 0;
        const std::wstring why = OpenHookFolderAt(parent.get(), DWM_HOOK_DIR_NAME_W, DwmHookFolderKind::ReadOnlyForDwm,
                                                  HookFolderPolicy::Product(), /*create=*/false, root);
        if (why == L"not found") return 0;
        if (!why.empty()) {
            err = L"Left alone: " + why;
            return -1;
        }
        root.Close();   // held without delete sharing while checked; nobody but an administrator can replace it now
        const DWORD e = DeleteChildAt(parent.get(), DWM_HOOK_DIR_NAME_W);
        if (e == 0 || e == ERROR_FILE_NOT_FOUND) return e == 0 ? 1 : 0;
        err = L"Not deleted (error " + std::to_wstring(e) + L"; is DwmHook.dll still loaded?)";
        return -1;
    }

    static std::vector<std::wstring> CollectTempFiles() {
        std::vector<std::wstring> out;
        const std::wstring sys = SystemTempDir();
        if (!sys.empty())
            for (const std::wstring& p : LegacyHookTempEntries(sys)) out.push_back(p);   // DesktopLUT_*, our DwmHook.dll
        const std::wstring user = UserTempDir();
        if (!user.empty() && !EqualsI(user, sys))
            for (const std::wstring& n : List(user, L"DesktopLUT_*.icm", true, false)) out.push_back(user + n);
        return out;
    }

private:
    // The display by its device path, as Windows reports it now (the topology may have changed since the snapshot).
    // A display step asks hundreds of times in a row (one removal per name and list): the answer is kept for a second.
    bool Find(const Display& d, DisplayInfo& out, HMONITOR* hmon) {
        if (!d.connected || d.key.empty()) return false;
        const ULONGLONG now = GetTickCount64();
        if (!hmon && cacheValid_ && EqualsI(cacheKey_, d.key) && now - cacheAt_ < 1000) {
            out = cacheInfo_;
            return true;
        }
        std::vector<DisplayInfo> live;
        if (!EnumerateDisplaysForMaxTml(live)) return false;
        bool found = false;
        for (const DisplayInfo& di : live) {
            if (EqualsI(di.devicePath, d.key)) { out = di; found = true; break; }
        }
        cacheValid_ = found;
        if (!found) return false;
        cacheKey_ = d.key;
        cacheInfo_ = out;
        cacheAt_ = now;
        if (hmon) {
            *hmon = nullptr;
            struct Ctx { const std::wstring* key; HMONITOR found; } ctx{ &d.key, nullptr };
            EnumDisplayMonitors(nullptr, nullptr, [](HMONITOR h, HDC, LPRECT, LPARAM lp) -> BOOL {
                Ctx* c = reinterpret_cast<Ctx*>(lp);
                DisplayInfo info;
                if (GetDisplayInfoForHMonitor(h, info) && _wcsicmp(info.devicePath.c_str(), c->key->c_str()) == 0) {
                    c->found = h;
                    return FALSE;
                }
                return TRUE;
            }, reinterpret_cast<LPARAM>(&ctx));
            *hmon = ctx.found;
        }
        return true;
    }

    bool inApp_;
    bool cacheValid_ = false;
    std::wstring cacheKey_;
    DisplayInfo cacheInfo_;
    ULONGLONG cacheAt_ = 0;
};

std::wstring Wide(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w((size_t)(n > 0 ? n : 0), L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}

std::wstring ExeDir() {
    wchar_t exe[MAX_PATH] = {};
    const DWORD n = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return {};
    std::wstring p(exe, n);
    const size_t slash = p.find_last_of(L"\\/");
    return slash == std::wstring::npos ? std::wstring() : p.substr(0, slash + 1);
}

// The command line's report: the console it was started from (attached when it can be), a file next to the exe, a
// message box when there is no console and no /quiet.
void Report(const std::string& text, bool failed, bool quiet) {
    const std::wstring dir = ExeDir();
    if (!dir.empty()) {
        const std::wstring reportPath = dir + L"DesktopLUT_uninstall.txt";
        // Refuse to follow a pre-existing symlink/reparse point while running elevated.
        HANDLE f = CreateFileW(reportPath.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS,
                               FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (f != INVALID_HANDLE_VALUE) {
            BY_HANDLE_FILE_INFORMATION fi{};
            if (GetFileInformationByHandle(f, &fi) && !(fi.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY))) {
                SetFilePointer(f, 0, nullptr, FILE_BEGIN);
                SetEndOfFile(f);
                DWORD wrote = 0;
                WriteFile(f, text.data(), (DWORD)text.size(), &wrote, nullptr);
            }
            CloseHandle(f);
        }
    }
    bool console = false;
    if (AttachConsole(ATTACH_PARENT_PROCESS)) {
        HANDLE out = CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                 OPEN_EXISTING, 0, nullptr);
        if (out != INVALID_HANDLE_VALUE) {
            const std::wstring w = L"\r\n" + Wide(text);
            DWORD wrote = 0;
            console = WriteConsoleW(out, w.c_str(), (DWORD)w.size(), &wrote, nullptr) != 0;
            CloseHandle(out);
        }
        FreeConsole();
    }
    if (!console && !quiet)
        MessageBoxW(nullptr, Wide(text).c_str(), L"DesktopLUT",
                    MB_OK | MB_SETFOREGROUND | MB_TOPMOST | (failed ? MB_ICONWARNING : MB_ICONINFORMATION));
}

}  // namespace

UINT ExitForUninstallMessage() {
    static const UINT msg = RegisterWindowMessageW(L"DesktopLUT.ExitForUninstall");
    return msg;
}

void ArmRealRun() { g_armed.store(true); }

bool RealRunArmed() { return g_armed.load(); }

bool UninstallRan() { return g_ran.load(); }

bool UninstallInProgress() { return g_inProgress.load(); }

State CollectStateInApp() {
    if (!RealRunArmed()) return State();
    std::vector<MonitorSettings> saved;
    {
        std::lock_guard<std::mutex> lock(g_monitorSettingsMutex);
        saved = g_gui.monitorSettings;
        saved.insert(saved.end(), g_gui.parkedSettings.begin(), g_gui.parkedSettings.end());
    }
    State s = Collect(saved, true);
    s.tempFiles = WinSystem::CollectTempFiles();
    return s;
}

Result RunInApp(const Plan& plan, const State& state) {
    if (!RealRunArmed()) return NotArmed(plan);   // before anything: no quiesce, no WinSystem, not even g_ran
    g_ran.store(true);
    struct InProgress {
        InProgress() { g_inProgress.store(true); }
        ~InProgress() { g_inProgress.store(false); }   // also when a step throws: the exit must stay possible
    } inProgress;
    QuiesceForUninstall();
    WinSystem sys(true);
    return Execute(plan, state, sys);
}

void RequestExitAfterUninstall() {
    const UINT msg = ExitForUninstallMessage();
    if (g_gui.hwndMain && msg) PostMessageW(g_gui.hwndMain, msg, 0, 0);
}

int RunCommandLine(bool quiet) {
    if (!RealRunArmed()) return 1;   // nothing read, nothing written, no report file
    g_ran.store(true);
    std::vector<MonitorSettings> saved;
    LoadMonitorSettingsPool(saved, GetIniPath().c_str());
    State state = Collect(saved, false);
    state.tempFiles = WinSystem::CollectTempFiles();
    const Plan plan = BuildPlan(state);
    WinSystem sys(false);
    const Result result = Execute(plan, state, sys);
    std::string text = std::string("DesktopLUT ") + DESKTOPLUT_VERSION_STR + " /uninstall: " +
                       (result.anyFailed ? "some steps failed." : "everything removed.") + "\r\n\r\n" +
                       ResultText(plan, result) +
                       "\r\nDelete the DesktopLUT folder to finish. Running DesktopLUT.exe again applies the settings "
                       "in its INI again.\r\n";
    Report(text, result.anyFailed, quiet);
    return result.anyFailed ? 1 : 0;
}

int ReportOtherInstanceRunning(bool quiet) {
    Report(std::string("DesktopLUT ") + DESKTOPLUT_VERSION_STR +
               " /uninstall: another DesktopLUT is running and did not exit. Nothing was changed.\r\n"
               "Exit it from its tray icon, then run DesktopLUT.exe /uninstall again.\r\n",
           true, quiet);
    return 2;
}

}  // namespace uninst
