// Calibration pipe server lifecycle (T2.4): the pipe is single-instance, so a client that connects and
// stalls — never sends its line, or never reads its reply — must not wedge it, and Stop must always
// be able to end the server, including while a request waits on the GUI thread. Runs the REAL server
// under this process's own pipe name, so it never reaches the user's running DesktopLUT.

#include "doctest.h"
#include "desktoplut_ipc_server.h"
#include "dwm_inject.h"
#include "globals.h"
#include "gui.h"
#include "ipc_client_check.h"
#include "ipc_json.h"
#include "ipc_validate.h"
#include "settings.h"
#include "../shared/dwm_hook_config.h"

#include <windows.h>
#include <atomic>
#include <cstring>
#include <cwchar>
#include <fstream>
#include <iostream>
#include <iterator>
#include <streambuf>
#include <string>
#include <thread>
#include <vector>

namespace {

// Never the production name: the user's DesktopLUT serves that, and a probe for it can land between two
// of its pipe instances — the test then arms its own server, and the live app answers the requests.
const std::wstring& TestPipeName() {
    static const std::wstring name =
        L"\\\\.\\pipe\\DesktopLUT.Tests.Calibration." + std::to_wstring(GetCurrentProcessId());
    return name;
}

bool PipeServed() {
    HANDLE h = CreateFileW(TestPipeName().c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0,
                           nullptr);
    if (h != INVALID_HANDLE_VALUE) { CloseHandle(h); return true; }
    return GetLastError() == ERROR_PIPE_BUSY;
}

HANDLE ConnectClient(DWORD timeoutMs = 3000) {
    const ULONGLONG until = GetTickCount64() + timeoutMs;
    for (;;) {
        HANDLE h = CreateFileW(TestPipeName().c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0,
                               nullptr);
        if (h != INVALID_HANDLE_VALUE) return h;
        if (GetTickCount64() >= until) return INVALID_HANDLE_VALUE;
        if (GetLastError() == ERROR_PIPE_BUSY) WaitNamedPipeW(TestPipeName().c_str(), 100);
        else Sleep(20);
    }
}

bool WriteLine(HANDLE h, const std::string& line) {
    const std::string data = line + "\n";
    DWORD n = 0;
    return WriteFile(h, data.data(), (DWORD)data.size(), &n, nullptr) && n == data.size();
}

std::string ReadLine(HANDLE h) {
    std::string out;
    char c = 0;
    DWORD n = 0;
    while (ReadFile(h, &c, 1, &n, nullptr) && n == 1) {
        if (c == '\n') break;
        out.push_back(c);
    }
    return out;
}

std::string RoundTrip(const std::string& request) {
    HANDLE h = ConnectClient();
    if (h == INVALID_HANDLE_VALUE) return "<no connection>";
    std::string reply;
    if (WriteLine(h, request)) reply = ReadLine(h);
    CloseHandle(h);
    return reply;
}

bool Contains(const std::string& s, const char* what) { return s.find(what) != std::string::npos; }

ULONGLONG MsToStop() {
    const ULONGLONG t0 = GetTickCount64();
    StopCalibrationIpcServer();
    return GetTickCount64() - t0;
}

void PumpFor(DWORD ms, const std::atomic<bool>* until = nullptr) {
    const ULONGLONG end = GetTickCount64() + ms;
    while (GetTickCount64() < end && !(until && until->load())) {
        MSG msg;
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
        Sleep(5);
    }
}

std::atomic<int> g_testCalibMessages{0};

LRESULT CALLBACK TestGuiWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_CALIB_CMD) {
        g_testCalibMessages.fetch_add(1);
        return HandleCalibrationGuiCommand(wp, lp);
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// Arms the server for one test and restores the globals it touched. The test pipe name stays set
// afterwards: nothing in the test process may serve the production name.
struct ArmedServer {
    bool oldEnabled = false;
    HWND oldMain = nullptr;
    HWND window = nullptr;
    explicit ArmedServer(bool withGuiWindow) {
        REQUIRE(SetCalibrationPipeNameForTesting(TestPipeName().c_str()));
        REQUIRE_FALSE(PipeServed());   // a server this test did not arm: never talk to it
        oldEnabled = g_calibrationControlEnabled.load();
        oldMain = g_gui.hwndMain;
        if (withGuiWindow) {
            WNDCLASSW wc{};
            wc.lpfnWndProc = TestGuiWndProc;
            wc.hInstance = GetModuleHandleW(nullptr);
            wc.lpszClassName = L"DesktopLUT_TestPipeGui";
            RegisterClassW(&wc);   // fails harmlessly when already registered
            window = CreateWindowExW(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr,
                                     wc.hInstance, nullptr);
            g_gui.hwndMain = window;
        } else {
            g_gui.hwndMain = nullptr;
        }
        g_testCalibMessages.store(0);
        g_calibrationControlEnabled.store(true);
        StartCalibrationIpcServer();
    }
    ~ArmedServer() {
        StopCalibrationIpcServer();
        g_calibrationControlEnabled.store(oldEnabled);
        g_gui.hwndMain = oldMain;
        if (window) {
            PumpFor(50);   // drain stale WM_CALIB_CMDs while the class's WndProc still exists
            DestroyWindow(window);
        }
    }
};

}  // namespace

TEST_CASE("Calibration pipe: a request round-trips; Stop and re-arm work") {
    ArmedServer server(false);

    CHECK(Contains(RoundTrip(R"({"method":"no.such.method"})"), "unknown method: no.such.method"));
    // Mutating methods need the GUI window; without one they fail cleanly instead of blocking.
    CHECK(Contains(RoundTrip(R"({"method":"mhc.__pipe_test"})"), "GUI window not available"));

    CHECK(MsToStop() < 1000);
    StartCalibrationIpcServer();
    CHECK(Contains(RoundTrip(R"({"method":"no.such.method"})"), "unknown method"));
}

TEST_CASE("Calibration pipe: state.get reports the user's Suspend beside running") {
    ArmedServer server(false);
    const bool old = g_userStopped.load();
    g_userStopped = true;
    std::string reply = RoundTrip(R"({"method":"state.get"})");
    CHECK(Contains(reply, "\"suspended\":true"));
    CHECK(Contains(reply, "\"running\":"));   // unchanged field, still there
    g_userStopped = false;
    reply = RoundTrip(R"({"method":"state.get"})");
    CHECK(Contains(reply, "\"suspended\":false"));
    g_userStopped = old;
}

TEST_CASE("Calibration pipe: state.get reports the interface's stage bypasses for every pair") {
    ArmedServer server(false);
    std::vector<MonitorSettings> saved;
    {
        std::lock_guard<std::mutex> lock(g_monitorSettingsMutex);
        saved = g_gui.monitorSettings;
        g_gui.monitorSettings.assign(1, MonitorSettings{});
        g_gui.monitorSettings[0].hdrLutBypass = true;
        g_gui.monitorSettings[0].sdrMHC.bypassGrayscale = true;
    }
    const std::string reply = RoundTrip(R"({"method":"state.get"})");
    CHECK(Contains(reply, "\"bypass_3dlut\":true"));       // 0:HDR
    CHECK(Contains(reply, "\"bypass_3dlut\":false"));      // 0:SDR
    CHECK(Contains(reply, "\"bypass_grayscale\":true"));   // 0:SDR
    CHECK(Contains(reply, "\"bypass_primaries\":false"));
    {
        std::lock_guard<std::mutex> lock(g_monitorSettingsMutex);
        g_gui.monitorSettings = saved;
    }
}

TEST_CASE("Calibration pipe: a client that connects and sends nothing does not block Stop") {
    ArmedServer server(false);

    HANDLE stalled = ConnectClient();
    REQUIRE(stalled != INVALID_HANDLE_VALUE);
    Sleep(100);   // the server is now inside its request read
    CHECK(MsToStop() < 1000);   // used to need the self-connect, which failed pipe-busy: 5 s + a leaked thread
    CloseHandle(stalled);

    StartCalibrationIpcServer();   // the old server is gone, so re-arming serves again
    CHECK(Contains(RoundTrip(R"({"method":"no.such.method"})"), "unknown method"));
}

TEST_CASE("Calibration pipe: a client that never reads its reply frees the pipe on its own") {
    ArmedServer server(false);

    HANDLE silent = ConnectClient();
    REQUIRE(silent != INVALID_HANDLE_VALUE);
    REQUIRE(WriteLine(silent, R"({"method":"no.such.method"})"));
    // FlushFileBuffers used to wait for this client to read - forever. Now the server waits a bounded
    // time for the close, then serves the next client.
    const ULONGLONG t0 = GetTickCount64();
    HANDLE next = ConnectClient(12000);
    const ULONGLONG waited = GetTickCount64() - t0;
    CHECK(next != INVALID_HANDLE_VALUE);
    CHECK(waited < 9000);
    if (next != INVALID_HANDLE_VALUE) {
        CHECK(WriteLine(next, R"({"method":"no.such.method"})"));
        CHECK(Contains(ReadLine(next), "unknown method"));
        CloseHandle(next);
    }
    CloseHandle(silent);
}

TEST_CASE("Calibration pipe: mutating requests run on the GUI thread; a disarm abandons a queued one") {
    ArmedServer server(true);
    REQUIRE(server.window != nullptr);

    SUBCASE("marshalled and answered while the GUI thread pumps") {
        std::atomic<bool> done{false};
        std::string reply;
        std::thread client([&] { reply = RoundTrip(R"({"method":"mhc.__pipe_test"})"); done = true; });
        PumpFor(5000, &done);
        client.join();
        CHECK(Contains(reply, "unknown method: mhc.__pipe_test"));   // reached HandleCalibrationGuiCommand
        CHECK(g_testCalibMessages.load() == 1);
    }

    SUBCASE("Stop while the GUI thread has not run it: fast, and the queued message runs nothing") {
        std::atomic<bool> done{false};
        std::string reply;
        std::thread client([&] { reply = RoundTrip(R"({"method":"mhc.__pipe_test"})"); done = true; });
        // Wait (without dispatching) until the request is queued for this thread.
        MSG peek;
        const ULONGLONG until = GetTickCount64() + 3000;
        while (!PeekMessageW(&peek, server.window, WM_CALIB_CMD, WM_CALIB_CMD, PM_NOREMOVE) &&
               GetTickCount64() < until)
            Sleep(5);
        CHECK(MsToStop() < 1000);   // a SendMessage-based marshal would have held the server here
        client.join();
        CHECK(done.load());
        CHECK_FALSE(Contains(reply, "unknown method"));   // the command did not run
        PumpFor(50);   // the stale WM_CALIB_CMD is delivered now...
        CHECK(g_testCalibMessages.load() == 1);   // ...and finds its call gone
    }
}

// ---- Per-connection client check (T2.2) -------------------------------------------------------
namespace {

HANDLE OwnPrimaryToken(DWORD access) {
    HANDLE token = nullptr, dup = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_DUPLICATE | TOKEN_QUERY, &token)) return nullptr;
    DuplicateTokenEx(token, access, nullptr, SecurityImpersonation, TokenPrimary, &dup);
    CloseHandle(token);
    return dup;
}

HANDLE LowIntegrityToken() {
    HANDLE dup = OwnPrimaryToken(TOKEN_QUERY | TOKEN_ADJUST_DEFAULT | TOKEN_DUPLICATE | TOKEN_IMPERSONATE |
                                 TOKEN_ASSIGN_PRIMARY);
    if (!dup) return nullptr;
    BYTE lowSid[SECURITY_MAX_SID_SIZE];
    DWORD size = sizeof(lowSid);
    TOKEN_MANDATORY_LABEL label{};
    if (!CreateWellKnownSid(WinLowLabelSid, nullptr, lowSid, &size)) { CloseHandle(dup); return nullptr; }
    label.Label.Sid = lowSid;
    label.Label.Attributes = SE_GROUP_INTEGRITY;
    if (!SetTokenInformation(dup, TokenIntegrityLevel, &label, sizeof(label) + GetLengthSid(lowSid))) {
        CloseHandle(dup);
        return nullptr;
    }
    return dup;
}

// The process token restricted to its own user SID: the pipe DACL still grants it, so the connection
// opens and only the per-connection check can refuse it.
HANDLE RestrictedToken() {
    HANDLE token = nullptr, restricted = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_DUPLICATE | TOKEN_QUERY | TOKEN_ASSIGN_PRIMARY, &token))
        return nullptr;
    const ipc_client::TokenIdentity self = ipc_client::ReadTokenIdentity(token);
    std::vector<BYTE> sid = self.userSid;
    SID_AND_ATTRIBUTES restrict{};
    restrict.Sid = sid.data();
    CreateRestrictedToken(token, 0, 0, nullptr, 0, nullptr, 1, &restrict, &restricted);
    CloseHandle(token);
    return restricted;
}

// Talks to the pipe while impersonating `primary` for the whole exchange — the server sees the
// context the client WROTE with (dynamic tracking), not only the one it opened with — and returns the reply.
std::string RoundTripAs(HANDLE primary, const std::string& request, bool* opened) {
    *opened = false;
    HANDLE imp = nullptr;
    if (!DuplicateTokenEx(primary, TOKEN_IMPERSONATE | TOKEN_QUERY, nullptr, SecurityImpersonation,
                          TokenImpersonation, &imp))
        return "<no impersonation token>";
    std::string reply;
    std::thread client([&] {
        if (!SetThreadToken(nullptr, imp)) { reply = "<SetThreadToken failed>"; return; }
        HANDLE h = ConnectClient();
        if (h == INVALID_HANDLE_VALUE) { RevertToSelf(); reply = "<open refused>"; return; }
        *opened = true;
        if (WriteLine(h, request)) reply = ReadLine(h);
        CloseHandle(h);
        RevertToSelf();
    });
    client.join();
    CloseHandle(imp);
    return reply;
}

}  // namespace

TEST_CASE("Calibration pipe client check: judging real tokens") {
    using namespace ipc_client;
    const TokenIdentity self = ReadProcessTokenIdentity();
    REQUIRE(self.valid);
    CHECK(self.integrityRid >= SECURITY_MANDATORY_MEDIUM_RID);
    CHECK_FALSE(self.appContainer);
    CHECK(Judge(self, self) == Verdict::Allowed);

    SUBCASE("a Low-integrity duplicate of our own token is refused") {
        HANDLE low = LowIntegrityToken();
        REQUIRE(low != nullptr);
        const TokenIdentity id = ReadTokenIdentity(low);
        CloseHandle(low);
        REQUIRE(id.valid);
        CHECK(id.userSid == self.userSid);
        CHECK(id.integrityRid == SECURITY_MANDATORY_LOW_RID);
        CHECK(Judge(id, self) == Verdict::BelowMediumIntegrity);
    }
    SUBCASE("a restricted token is refused") {
        HANDLE restricted = RestrictedToken();
        REQUIRE(restricted != nullptr);
        const TokenIdentity id = ReadTokenIdentity(restricted);
        CloseHandle(restricted);
        REQUIRE(id.valid);
        CHECK(id.restricted);
        CHECK(Judge(id, self) == Verdict::Restricted);
    }
    SUBCASE("another user is refused, SYSTEM is allowed, an unreadable identity is refused") {
        TokenIdentity other = self;
        BYTE sid[SECURITY_MAX_SID_SIZE];
        DWORD size = sizeof(sid);
        REQUIRE(CreateWellKnownSid(WinLocalServiceSid, nullptr, sid, &size));
        other.userSid.assign(sid, sid + size);
        CHECK(Judge(other, self) == Verdict::OtherUser);

        size = sizeof(sid);
        REQUIRE(CreateWellKnownSid(WinLocalSystemSid, nullptr, sid, &size));
        other.userSid.assign(sid, sid + size);
        CHECK(Judge(other, self) == Verdict::Allowed);

        CHECK(Judge(TokenIdentity{}, self) == Verdict::Unidentified);
        CHECK(Judge(self, TokenIdentity{}) == Verdict::Unidentified);   // no server identity: fail closed
        TokenIdentity container = self;
        container.appContainer = true;
        CHECK(Judge(container, self) == Verdict::AppContainer);
    }
}

TEST_CASE("Calibration pipe client check: enforced on the real pipe") {
    ArmedServer server(false);

    SUBCASE("a restricted-token client reaches the pipe and is refused per connection") {
        HANDLE restricted = RestrictedToken();
        REQUIRE(restricted != nullptr);
        bool opened = false;
        const std::string reply = RoundTripAs(restricted, R"({"method":"no.such.method"})", &opened);
        CloseHandle(restricted);
        CHECK(opened);
        CHECK(Contains(reply, "client not permitted: client token is restricted"));
        CHECK_FALSE(Contains(reply, "unknown method"));   // never dispatched
    }
    SUBCASE("a Low-integrity client is refused (by the pipe's label or the check)") {
        HANDLE low = LowIntegrityToken();
        REQUIRE(low != nullptr);
        bool opened = false;
        const std::string reply = RoundTripAs(low, R"({"method":"no.such.method"})", &opened);
        CloseHandle(low);
        if (opened) CHECK(Contains(reply, "client not permitted"));
        else        CHECK(reply == "<open refused>");
        CHECK_FALSE(Contains(reply, "unknown method"));
    }
    SUBCASE("our own token is served") {
        CHECK(Contains(RoundTrip(R"({"method":"no.such.method"})"), "unknown method"));
    }
}

TEST_CASE("IPC path validation rejects UNC, device paths, NULs, and type mismatches") {
    std::wstring canon;
    std::string err;

    CHECK_FALSE(ipc_val::ValidateLocalDiskPath(L"", false, canon, err, "cube_path"));
    CHECK_FALSE(ipc_val::ValidateLocalDiskPath(L"\\\\attacker\\share\\lut.cube", false, canon, err, "cube_path"));
    CHECK_FALSE(ipc_val::ValidateLocalDiskPath(L"\\\\.\\pipe\\DesktopLUT.Calibration", false, canon, err, "cube_path"));
    CHECK_FALSE(ipc_val::ValidateLocalDiskPath(L"\\\\?\\C:\\Windows\\win.ini", false, canon, err, "cube_path"));

    std::wstring withNul = L"C:\\Windows\\win.ini";
    withNul.push_back(L'\0');
    withNul += L".cube";
    CHECK_FALSE(ipc_val::ValidateLocalDiskPath(withNul, false, canon, err, "cube_path"));

    // Real local temp directory + regular file
    wchar_t tmpDir[MAX_PATH]{};
    REQUIRE(GetTempPathW(MAX_PATH, tmpDir) > 0);
    CHECK(ipc_val::ValidateLocalDiskPath(tmpDir, true, canon, err, "dir"));
    CHECK_FALSE(ipc_val::ValidateLocalDiskPath(tmpDir, false, canon, err, "cube_path"));

    wchar_t tmpFile[MAX_PATH]{};
    REQUIRE(GetTempFileNameW(tmpDir, L"dlv", 0, tmpFile) != 0);
    CHECK(ipc_val::ValidateLocalDiskPath(tmpFile, false, canon, err, "cube_path"));
    CHECK_FALSE(ipc_val::ValidateLocalDiskPath(tmpFile, true, canon, err, "dir"));
    DeleteFileW(tmpFile);
}

TEST_CASE("Calibration pipe: runtime.clear_3dlut and runtime.set_3dlut additive hook_delivery/hook_gen schema and internal fallback guard") {
    struct ScopedIniGuard {
        std::wstring iniPath = GetIniPath();
        bool existedBefore = (GetFileAttributesW(iniPath.c_str()) != INVALID_FILE_ATTRIBUTES);
        ~ScopedIniGuard() {
            if (!existedBefore) _wremove(iniPath.c_str());
        }
    } iniGuard;

    struct ScopedPipeTempFile {
        std::wstring path;
        explicit ScopedPipeTempFile(const wchar_t* tag) {
            wchar_t dir[MAX_PATH] = {};
            REQUIRE(GetTempPathW(MAX_PATH, dir) > 0);
            path = std::wstring(dir) + L"dlut_pipe_" + tag + L"_" + std::to_wstring(GetCurrentProcessId()) + L".cube";
        }
        ~ScopedPipeTempFile() { _wremove(path.c_str()); }
    };

    const bool savedHookMode = g_dwmHookMode.load();
    const bool savedRunning = g_gui.isRunning.load();
    const bool savedStopped = g_userStopped.load();
    std::vector<MonitorSettings> savedSettings;
    {
        std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
        savedSettings = g_gui.monitorSettings;
        g_gui.monitorSettings.assign(1, MonitorSettings{});
    }
    g_dwmHookMode.store(false);
    g_gui.isRunning.store(false);
    g_userStopped.store(false);

    struct StateRestore {
        bool hm; bool run; bool stop;
        std::vector<MonitorSettings> ms;
        ~StateRestore() {
            g_dwmHookMode.store(hm);
            g_gui.isRunning.store(run);
            g_userStopped.store(stop);
            std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
            g_gui.monitorSettings = std::move(ms);
        }
    } restore{ savedHookMode, savedRunning, savedStopped, std::move(savedSettings) };

    ArmedServer server(true);
    REQUIRE(server.window != nullptr);

    auto callWithGuiPump = [&](const std::string& reqJson) -> std::string {
        std::atomic<bool> done{ false };
        std::string reply;
        std::thread client([&] { reply = RoundTrip(reqJson); done = true; });
        PumpFor(5000, &done);
        client.join();
        return reply;
    };

    // 1. runtime.clear_3dlut returns additive hook_delivery ("none") + hook_gen (0) and strips internal _lut_ack marker.
    {
        const std::string reply = callWithGuiPump(R"({"method":"runtime.clear_3dlut","params":{"monitor":0,"mode":"SDR"}})");
        CHECK(Contains(reply, "\"ok\":true"));
        CHECK(Contains(reply, "\"monitor_mode\":\"0:SDR\""));
        CHECK(Contains(reply, "\"hook_delivery\":\"none\""));
        CHECK(Contains(reply, "\"hook_gen\":0"));
        CHECK(Contains(reply, "\"runtime\":{}"));
        CHECK_FALSE(Contains(reply, "_lut_ack"));
    }

    // 2. runtime.set_3dlut rejects malformed .cube files cleanly without touching live layers.
    {
        ScopedPipeTempFile badCube(L"bad_lut");
        {
            std::ofstream f(badCube.path, std::ios::binary | std::ios::trunc);
            f << "NOT_A_VALID_3D_LUT\n";
        }
        std::string escapedPath;
        for (wchar_t wc : badCube.path) {
            if (wc == L'\\') escapedPath += "\\\\";
            else escapedPath.push_back(static_cast<char>(wc));
        }
        const std::string req = std::string(R"({"method":"runtime.set_3dlut","params":{"monitor":0,"mode":"SDR","cube_path":")") +
                                escapedPath + R"("}})";
        const std::string reply = callWithGuiPump(req);
        CHECK(Contains(reply, "\"ok\":false"));
        CHECK(Contains(reply, "not a valid 3D LUT"));
        CHECK_FALSE(Contains(reply, "_lut_ack"));
    }

    // 3. Internal live-LUT fallback command (_internal.lut_reinject) cannot be invoked directly by an external pipe client.
    {
        const std::string reply = RoundTrip(R"({"method":"_internal.lut_reinject","params":{"left":0,"top":0,"hdr":false,"gen":1}})");
        CHECK(Contains(reply, "\"ok\":false"));
        CHECK(Contains(reply, "unknown method: _internal.lut_reinject"));
    }

    // 4. state.get reports CP5 extra_modules neutrality / calibration suppression block under hook.
    {
        const std::string reply = RoundTrip(R"({"method":"state.get"})");
        CHECK(Contains(reply, "\"ok\":true"));
        CHECK(Contains(reply, "\"extra_modules\":"));
        CHECK(Contains(reply, "\"deband_strength\":"));
        CHECK(Contains(reply, "\"warmth_kelvin\":"));
        CHECK(Contains(reply, "\"analysis_mode\":"));
    }
}

namespace {

// Redirects EnsureDwmHookTelemetry()'s Global\DesktopLUT_DwmHook_Telemetry creation to an in-process
// anonymous mapping so unelevated test runs succeed and never touch a live DesktopLUT host's section.
struct TestAnonTelemetryHarness {
    using CreateFileMappingW_t = decltype(&CreateFileMappingW);
    static inline CreateFileMappingW_t realFn = &CreateFileMappingW;
    static inline HANDLE anonHandle = nullptr;

    static HANDLE WINAPI HookedCreateFileMappingW(
        HANDLE hFile,
        LPSECURITY_ATTRIBUTES lpAttr,
        DWORD flProtect,
        DWORD maxHigh,
        DWORD maxLow,
        LPCWSTR lpName) {
        if (lpName && std::wcscmp(lpName, DWM_HOOK_TELEMETRY_NAME) == 0) {
            HANDLE h = realFn(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, maxHigh, maxLow, nullptr);
            if (h) {
                if (anonHandle) {
                    CloseHandle(anonHandle);
                    anonHandle = nullptr;
                }
                DuplicateHandle(GetCurrentProcess(), h, GetCurrentProcess(), &anonHandle, 0, FALSE, DUPLICATE_SAME_ACCESS);
                SetLastError(0);
            }
            return h;
        }
        return realFn(hFile, lpAttr, flProtect, maxHigh, maxLow, lpName);
    }

    struct ScopedIatPatch {
        void** slot = nullptr;
        void* orig = nullptr;
        ScopedIatPatch() {
            auto* base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
            if (!base) return;
            auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
            if (dos->e_magic != IMAGE_DOS_SIGNATURE) return;
            auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
            if (nt->Signature != IMAGE_NT_SIGNATURE) return;
            const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
            if (dir.VirtualAddress == 0 || dir.Size == 0) return;
            auto* imp = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress);
            for (; imp->Name != 0; ++imp) {
                if (imp->OriginalFirstThunk == 0 || imp->FirstThunk == 0) continue;
                auto* origThunk = reinterpret_cast<IMAGE_THUNK_DATA*>(base + imp->OriginalFirstThunk);
                auto* iatThunk = reinterpret_cast<IMAGE_THUNK_DATA*>(base + imp->FirstThunk);
                for (; origThunk->u1.AddressOfData != 0; ++origThunk, ++iatThunk) {
                    if (IMAGE_SNAP_BY_ORDINAL(origThunk->u1.Ordinal)) continue;
                    auto* byName = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + origThunk->u1.AddressOfData);
                    if (std::strcmp(byName->Name, "CreateFileMappingW") == 0) {
                        DWORD oldProt = 0;
                        if (VirtualProtect(&iatThunk->u1.Function, sizeof(void*), PAGE_READWRITE, &oldProt)) {
                            slot = reinterpret_cast<void**>(&iatThunk->u1.Function);
                            orig = *slot;
                            realFn = reinterpret_cast<CreateFileMappingW_t>(orig);
                            *slot = reinterpret_cast<void*>(&HookedCreateFileMappingW);
                            VirtualProtect(&iatThunk->u1.Function, sizeof(void*), oldProt, &oldProt);
                        }
                        return;
                    }
                }
            }
        }
        ~ScopedIatPatch() {
            if (slot && orig) {
                DWORD oldProt = 0;
                if (VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &oldProt)) {
                    *slot = orig;
                    VirtualProtect(slot, sizeof(void*), oldProt, &oldProt);
                }
            }
        }
    };
};

} // namespace

TEST_CASE("Calibration pipe: state.get reports additive CP4 sdr_gamma_armed_flags, sdr_gamma_live_capable, and sdr_gamma_host_state") {
    ResetCp4LiveForTest();
    {
        TestAnonTelemetryHarness::ScopedIatPatch patch;
        ResetDwmHookTelemetry();
    }
    REQUIRE(TestAnonTelemetryHarness::anonHandle != nullptr);

    auto* view = static_cast<DwmHookTelemetryBlockV2*>(
        MapViewOfFile(TestAnonTelemetryHarness::anonHandle, FILE_MAP_WRITE, 0, 0, sizeof(DwmHookTelemetryBlockV2)));
    REQUIRE(view != nullptr);

    struct TelemetryCleanup {
        DwmHookTelemetryBlockV2* v;
        ~TelemetryCleanup() {
            if (v) UnmapViewOfFile(v);
            ResetDwmHookTelemetry();
            ResetCp4LiveForTest();
        }
    } cleanup{ view };

    ArmedServer server(false);

    // 1. Passive / V1 telemetry (no V2 sdrGamma status tail): reports sdr_gamma_armed_flags=1,
    //    sdr_gamma_live_capable=false, and sdr_gamma_host_state="off".
    {
        std::memset(view, 0, sizeof(*view));
        view->base.magic = DWM_HOOK_TELEMETRY_MAGIC;
        view->base.version = DWM_HOOK_TELEMETRY_VERSION;
        view->base.dwmPid = 12345u;
        view->base.sdrGammaHookArmed = DWM_HOOK_SDR_GAMMA_FLAG_ARMED;

        const std::string reply = RoundTrip(R"({"method":"state.get"})");
        CHECK(Contains(reply, "\"ok\":true"));
        CHECK(Contains(reply, "\"sdr_gamma_hook_armed\":true"));
        CHECK(Contains(reply, "\"sdr_gamma_armed_flags\":1"));
        CHECK(Contains(reply, "\"sdr_gamma_live_capable\":false"));
        CHECK(Contains(reply, "\"sdr_gamma_host_state\":\"off\""));
        CHECK_FALSE(Contains(reply, "\"sdr_gamma_status\":"));
    }

    // 2. CP4 V2 live-evict telemetry (capability == 2, armed + live_avail + latched + acm_guard = 15):
    //    reports sdr_gamma_armed_flags=15, sdr_gamma_live_capable=true, sdr_gamma_host_state="off", and sdr_gamma_status.
    {
        view->base.sdrGammaHookArmed =
            DWM_HOOK_SDR_GAMMA_FLAG_ARMED |
            DWM_HOOK_SDR_GAMMA_FLAG_LIVE_AVAIL |
            DWM_HOOK_SDR_GAMMA_FLAG_LATCHED |
            DWM_HOOK_SDR_GAMMA_FLAG_ACM_GUARD;
        view->base.sdrGammaSpliceCount = 2u;

        view->sdrGamma.magic = DWM_HOOK_SDR_STATUS_MAGIC;
        view->sdrGamma.version = DWM_HOOK_SDR_STATUS_VERSION;
        view->sdrGamma.seq = 2u; // even = consistent seqlock snapshot
        view->sdrGamma.capability = 2u;
        view->sdrGamma.latched = 1u;
        view->sdrGamma.acmGuarded = 1u;
        view->sdrGamma.serial = 4u;
        view->sdrGamma.lastResult = DWM_HOOK_SDR_SWEEP_OK;
        view->sdrGamma.devices = 1u;
        view->sdrGamma.boostClass = 2u;
        view->sdrGamma.spliced = 2u;
        view->sdrGamma.evicted = 2u;

        const std::string reply = RoundTrip(R"({"method":"state.get"})");
        CHECK(Contains(reply, "\"ok\":true"));
        CHECK(Contains(reply, "\"sdr_gamma_hook_armed\":true"));
        CHECK(Contains(reply, "\"sdr_gamma_armed_flags\":15"));
        CHECK(Contains(reply, "\"sdr_gamma_live_capable\":true"));
        CHECK(Contains(reply, "\"sdr_gamma_host_state\":\"off\""));
        CHECK(Contains(reply, "\"sdr_gamma_status\":"));
        CHECK(Contains(reply, "\"capability\":2"));
        CHECK(Contains(reply, "\"latched\":1"));
        CHECK(Contains(reply, "\"acm_guarded\":1"));
        CHECK(Contains(reply, "\"evicted\":2"));
    }
}

namespace {

// Preserves or removes bin\Test\DesktopLUT.ini across pipe tests that invoke SaveSettings().
struct ScopedTestIniGuard {
    std::wstring path;
    bool existed = false;
    std::vector<char> originalBytes;

    ScopedTestIniGuard() : path(GetIniPath()) {
        const DWORD attr = GetFileAttributesW(path.c_str());
        if (attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY)) {
            existed = true;
            std::ifstream f(path, std::ios::binary);
            originalBytes.assign((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        }
    }

    ~ScopedTestIniGuard() {
        if (existed) {
            std::ofstream f(path, std::ios::binary | std::ios::trunc);
            if (!originalBytes.empty())
                f.write(originalBytes.data(), static_cast<std::streamsize>(originalBytes.size()));
        } else {
            DeleteFileW(path.c_str());
        }
    }
};

std::string RoundTripPumped(const std::string& request) {
    std::atomic<bool> done{ false };
    std::string reply;
    std::thread client([&] {
        reply = RoundTrip(request);
        done.store(true, std::memory_order_release);
    });
    PumpFor(5000, &done);
    client.join();
    return reply;
}

// Scoped std::cout streambuf that triggers std::ios_base::failure when a target substring is logged,
// allowing deterministic pure-C++ exception unwind testing inside GUI-thread pipe handlers.
struct ScopedCoutThrowOnSubstring {
    struct ThrowBuf : std::streambuf {
        std::streambuf* underlying = nullptr;
        const char* needle = nullptr;
        std::string window;

        int overflow(int ch) override {
            if (ch == traits_type::eof()) return traits_type::not_eof(ch);
            window.push_back(static_cast<char>(ch));
            if (window.size() > 256u) window.erase(0, window.size() - 128u);
            if (needle && window.find(needle) != std::string::npos)
                return traits_type::eof(); // sets badbit -> throws std::ios_base::failure
            return underlying ? underlying->sputc(static_cast<char>(ch)) : ch;
        }
    };

    ThrowBuf buf;
    std::streambuf* prevBuf = nullptr;
    std::ios_base::iostate prevExcept = std::ios_base::goodbit;

    explicit ScopedCoutThrowOnSubstring(const char* substr) {
        prevBuf = std::cout.rdbuf();
        prevExcept = std::cout.exceptions();
        buf.underlying = prevBuf;
        buf.needle = substr;
        std::cout.clear();
        std::cout.rdbuf(&buf);
        std::cout.exceptions(std::ios::badbit);
    }

    ~ScopedCoutThrowOnSubstring() {
        std::cout.exceptions(std::ios::goodbit);
        std::cout.rdbuf(prevBuf);
        std::cout.clear();
        std::cout.exceptions(prevExcept);
    }
};

} // namespace

TEST_CASE("Calibration pipe: layers.set desktop_gamma clears dgHotkeyOff, reports effective state, and rolls back dgHotkeyOff on failure") {
    ScopedTestIniGuard iniGuard;
    ArmedServer server(true);
    REQUIRE(server.window != nullptr);

    struct LayersStateGuard {
        std::vector<MonitorSettings> savedSettings;
        bool oldUserDg = g_userDesktopGammaMode.load();
        bool oldDg = g_desktopGammaMode.load();
        bool oldWl = g_gammaWhitelistActive.load();
        LayersStateGuard() {
            std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
            savedSettings = g_gui.monitorSettings;
        }
        ~LayersStateGuard() {
            {
                std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
                g_gui.monitorSettings = savedSettings;
            }
            g_userDesktopGammaMode.store(oldUserDg);
            g_desktopGammaMode.store(oldDg);
            g_gammaWhitelistActive.store(oldWl);
        }
    } stateGuard;

    constexpr int kVirtMon = 9;
    {
        std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
        g_gui.monitorSettings.assign(10, MonitorSettings{});
        MonitorSettings& ms = g_gui.monitorSettings[kVirtMon];
        ms.hdrMHC.enabled = true;
        ms.hdrMHC.profileName.clear(); // unnamed -> zero physical MSCMS calls
        ms.hdrMHC.desktopGammaEnabled = true;
        ms.hdrMHC.dgHotkeyOff = true;  // setting is ON, but hotkey holds this display OFF
    }
    g_gammaWhitelistActive.store(false);
    g_userDesktopGammaMode.store(false);
    g_desktopGammaMode.store(false);

    // 1. While dgHotkeyOff is true, state.get reports effective desktop_gamma == false for 9:HDR.
    {
        const std::string stReply = RoundTrip(R"({"method":"state.get"})");
        CHECK(Contains(stReply, "\"ok\":true"));
        const size_t pos = stReply.find("\"9:HDR\":{");
        REQUIRE(pos != std::string::npos);
        const std::string slice = stReply.substr(pos, 220);
        CHECK(Contains(slice.c_str(), "\"desktop_gamma\":false"));
    }

    // 1b. Asking for desktop_gamma=false when already held off by the hotkey is a clean no-op:
    //     preserves desktopGammaEnabled=true and dgHotkeyOff=true without wiping the setting.
    {
        const std::string noopReply = RoundTripPumped(
            R"({"method":"layers.set","params":{"monitor":9,"mode":"HDR","desktop_gamma":false}})");
        CHECK(Contains(noopReply, "\"ok\":true"));
        std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
        CHECK(g_gui.monitorSettings[kVirtMon].hdrMHC.desktopGammaEnabled);
        CHECK(g_gui.monitorSettings[kVirtMon].hdrMHC.dgHotkeyOff);
    }

    // 2. layers.set with desktop_gamma=true (even though desktopGammaEnabled was already true!) clears dgHotkeyOff,
    //    reports before.desktop_gamma == false and after.desktop_gamma == true, and updates g_userDesktopGammaMode.
    {
        const std::string reply = RoundTripPumped(
            R"({"method":"layers.set","params":{"monitor":9,"mode":"HDR","desktop_gamma":true}})");
        CHECK(Contains(reply, "\"ok\":true"));
        const size_t bPos = reply.find("\"before\":{");
        const size_t aPos = reply.find("\"after\":{");
        REQUIRE(bPos != std::string::npos);
        REQUIRE(aPos != std::string::npos);
        CHECK(Contains(reply.substr(bPos, aPos - bPos).c_str(), "\"desktop_gamma\":false"));
        CHECK(Contains(reply.substr(aPos).c_str(), "\"desktop_gamma\":true"));

        {
            std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
            CHECK(g_gui.monitorSettings[kVirtMon].hdrMHC.desktopGammaEnabled);
            CHECK_FALSE(g_gui.monitorSettings[kVirtMon].hdrMHC.dgHotkeyOff);
        }
        CHECK(g_userDesktopGammaMode.load());
        CHECK(g_desktopGammaMode.load());
    }

    // 3. Rollback on RegenerateMhcIfActive failure: when a named profile fails to rebuild (unreadable 1D cube source,
    //    failing inside BuildMHC2ParamsForPerm before any physical display / MSCMS call), DoLayersSet rolls back BOTH
    //    desktopGammaEnabled and dgHotkeyOff to their prior values.
    {
        {
            std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
            MHCSettings& m = g_gui.monitorSettings[kVirtMon].hdrMHC;
            m.enabled = true;
            m.profileName = L"DesktopLUT_TestRollback_HDR.icm";
            m.sourceFilePath = L"Z:\\__dlut_missing_rollback_source__.cube";
            m.sourceIs1DCube = true;
            m.desktopGammaEnabled = true;
            m.dgHotkeyOff = true;
        }

        const std::string failReply = RoundTripPumped(
            R"({"method":"layers.set","params":{"monitor":9,"mode":"HDR","desktop_gamma":true}})");
        CHECK(Contains(failReply, "\"ok\":false"));
        CHECK(Contains(failReply, "could not be rebuilt"));

        {
            std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
            const MHCSettings& m = g_gui.monitorSettings[kVirtMon].hdrMHC;
            CHECK(m.desktopGammaEnabled);
            CHECK(m.dgHotkeyOff); // rolled back to true!
        }
    }
}

namespace {

// A small valid FLD1 file (PQ): 16 x 9 zones of 240 x 240 px, A0 18000 px^2, 300 nits, the spread inside its own zone.
// STAR TUNING's AUTO gives it area 160 / 640 px^2, reach 1, even_reach 2, keep_nits 110, span 25.
struct StarPanelFile {
    std::wstring path;
    StarPanelFile() {
        wchar_t tmp[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, tmp);
        path = std::wstring(tmp) + L"desktoplut_test_star_panel_" + std::to_wstring(GetCurrentProcessId()) + L".bin";
        std::vector<uint32_t> w(32, 0);
        auto F = [&](size_t i, float v) { std::memcpy(&w[i], &v, 4); };
        w[0] = 0x464C4431u;                                              // 'FLD1'
        w[1] = 16; w[2] = 9; w[3] = 1; w[4] = 240; w[5] = 240;           // cols, rows, sub, the cell
        w[8] = w[9] = w[10] = w[11] = 1;                                 // reaches
        w[12] = 16;                                                      // curve entries
        F(13, 300.0f); F(14, 0.002f); F(15, 18000.0f);                   // white, tmin, A0
        F(16, 0.2627f); F(17, 0.678f); F(18, 0.0593f);
        F(19, 0.25f); F(20, 4.0f); F(21, 0.5f); F(22, -4.6f); F(23, 9.2f);
        for (int i = 0; i < 16; i++) { w.push_back(0); F(w.size() - 1, (float)i / 15.0f); }
        for (int table = 0; table < 2; table++)
            for (int i = 0; i < 9; i++) { w.push_back(0); F(w.size() - 1, i == 4 ? 0.6f : 0.05f); }
        std::ofstream f(path, std::ios::binary | std::ios::trunc);
        f.write(reinterpret_cast<const char*>(w.data()), static_cast<std::streamsize>(w.size() * 4));
    }
    ~StarPanelFile() { DeleteFileW(path.c_str()); }
};

ipc_json::JsonValue ParseReply(const std::string& text) {
    try {
        ipc_json::JsonParser p(text);
        return p.parse();
    } catch (const std::exception&) {
        return {};
    }
}

}  // namespace

TEST_CASE("Calibration pipe: runtime.fald_starfield auto (STAR TUNING) and state.get's numbers in effect") {
    ScopedTestIniGuard iniGuard;
    ArmedServer server(true);
    REQUIRE(server.window != nullptr);

    struct SettingsGuard {
        std::vector<MonitorSettings> saved;
        SettingsGuard() {
            std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
            saved = g_gui.monitorSettings;
        }
        ~SettingsGuard() {
            std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
            g_gui.monitorSettings = saved;
        }
    } settingsGuard;

    const StarPanelFile panel;
    constexpr int kMon = 9;   // no physical display behind it
    {
        std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
        g_gui.monitorSettings.assign(10, MonitorSettings{});
        g_gui.monitorSettings[kMon].hdrColorCorrection.fald.paramsPath = panel.path;   // HDR has a file, SDR none
    }
    auto stored = [&](bool hdr) {
        std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
        const MonitorSettings& ms = g_gui.monitorSettings[kMon];
        return (hdr ? ms.hdrColorCorrection : ms.sdrColorCorrection).fald.star;
    };
    auto store = [&](bool hdr, const FaldStarfieldSettings& s) {
        std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
        MonitorSettings& ms = g_gui.monitorSettings[kMon];
        (hdr ? ms.hdrColorCorrection : ms.sdrColorCorrection).fald.star = s;
    };
    auto call = [&](const char* mode, const char* params) {
        return ParseReply(RoundTripPumped(std::string(R"({"method":"runtime.fald_starfield","params":{"monitor":9,"mode":")") +
                                          mode + "\"" + params + "}}"));
    };
    auto result = [&](const ipc_json::JsonValue& reply) -> ipc_json::JsonValue {
        const ipc_json::JsonValue* ok = reply.find("ok");
        const ipc_json::JsonValue* r = reply.find("result");
        REQUIRE_MESSAGE((ok && ok->b && r), reply.getStr("error"));
        return *r;
    };
    auto errorOf = [&](const ipc_json::JsonValue& reply) {
        const ipc_json::JsonValue* ok = reply.find("ok");
        return (ok && !ok->b) ? reply.getStr("error") : std::string("<no error>");
    };
    auto isBool = [](const ipc_json::JsonValue& v, const char* key, bool want) {
        const ipc_json::JsonValue* b = v.find(key);
        return b && b->type == ipc_json::JsonValue::Bool && b->b == want;
    };
    struct Numbers { double keep, even, lo, hi, reach; };
    auto numbers = [](const ipc_json::JsonValue& v, const std::string& prefix, const Numbers& n) {
        return v.getNum(prefix + "keep_nits", -1) == n.keep && v.getNum(prefix + "even_reach", -1) == n.even &&
               v.getNum(prefix + "area_lo", -1) == n.lo && v.getNum(prefix + "area_hi", -1) == n.hi &&
               v.getNum(prefix + "reach", -1) == n.reach;
    };
    // state.get for one mode: the switch, the stored numbers, the ones in effect and where they come from
    auto checkState = [&](const char* mode, bool autoTune, const Numbers& storedN, const char* source, const Numbers& eff, double span) {
        CAPTURE(std::string(mode));
        const ipc_json::JsonValue st = ParseReply(RoundTrip(R"({"method":"state.get"})"));
        const ipc_json::JsonValue* r = st.find("result");
        REQUIRE(r);
        const ipc_json::JsonValue* layers = r->find("layers");
        REQUIRE(layers);
        const ipc_json::JsonValue* l = layers->find(std::string("9:") + mode);
        REQUIRE(l);
        CHECK(isBool(*l, "fald_star_auto", autoTune));
        CHECK(numbers(*l, "fald_star_", storedN));
        const ipc_json::JsonValue* e = l->find("fald_star_effective");
        REQUIRE(e);
        CHECK(e->getStr("source") == source);
        CHECK(numbers(*e, "", eff));
        CHECK(e->getNum("span", -1) == span);
        CHECK(e->members.size() == 7u);
    };
    const Numbers v1 = { 100, 8, 40, 160, 2 }, panelAuto = { 110, 2, 160, 640, 1 };

    // the defaults: AUTO in both modes, from the panel file where there is one
    checkState("HDR", true, v1, "auto", panelAuto, 25);
    checkState("SDR", true, v1, "fallback", v1, 12);

    SUBCASE("auto false alone starts from the AUTO numbers; auto true keeps the stored ones") {
        ipc_json::JsonValue r = result(call("HDR", R"(,"auto":false,"even":0.5)"));
        CHECK(r.getStr("monitor_mode") == "9:HDR");
        CHECK(isBool(r, "auto", false));
        CHECK(numbers(r, "", panelAuto));
        CHECK(r.getNum("even") == 0.5);                          // the key AUTO does not govern was applied too
        checkState("HDR", false, panelAuto, "custom", panelAuto, 25);
        checkState("SDR", true, v1, "fallback", v1, 12);         // per mode
        // again: nothing to switch, nothing to copy
        r = result(call("HDR", R"(,"auto":false)"));
        CHECK(numbers(r, "", panelAuto));
        // the user's number survives AUTO and comes back
        result(call("HDR", R"(,"keep_nits":250)"));
        r = result(call("HDR", R"(,"auto":true)"));
        CHECK(isBool(r, "auto", true));
        CHECK(numbers(r, "", { 250, 2, 160, 640, 1 }));          // the reply's numbers are the stored ones
        checkState("HDR", true, { 250, 2, 160, 640, 1 }, "auto", panelAuto, 25);
        r = result(call("HDR", R"(,"auto":false)"));
        CHECK(numbers(r, "", { 250, 2, 160, 640, 1 }));
    }
    SUBCASE("auto false without a usable panel file keeps the old defaults") {
        const ipc_json::JsonValue r = result(call("SDR", R"(,"auto":false)"));
        CHECK(isBool(r, "auto", false));
        CHECK(numbers(r, "", v1));
        checkState("SDR", false, v1, "custom", v1, 12);
        // CUSTOM at the old defaults is a choice: asking for CUSTOM again must not move them once a file is there
        {
            std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
            g_gui.monitorSettings[kMon].sdrColorCorrection.fald.paramsPath = panel.path;
        }
        CHECK(numbers(result(call("SDR", R"(,"auto":false)")), "", v1));
    }
    SUBCASE("auto false with governed keys: those numbers, nothing copied") {
        const ipc_json::JsonValue r = result(call("HDR", R"(,"auto":false,"area_hi":300)"));
        CHECK(isBool(r, "auto", false));
        CHECK(numbers(r, "", { 100, 8, 40, 300, 2 }));
        checkState("HDR", false, { 100, 8, 40, 300, 2 }, "custom", { 100, 8, 40, 300, 2 }, 17);
    }
    SUBCASE("a governed key without auto switches to CUSTOM (clients older than AUTO keep their numbers)") {
        for (const char* key : { R"(,"keep_nits":60)", R"(,"even_reach":6)", R"(,"area_lo":30)", R"(,"area_hi":200)", R"(,"reach":3)" }) {
            CAPTURE(std::string(key));
            store(true, FaldStarfieldSettings{});
            CHECK(isBool(result(call("HDR", key)), "auto", false));
            CHECK_FALSE(stored(true).autoTune);
        }
        CHECK(stored(true).reach == 3u);
        CHECK(stored(true).keepNits == 100.0f);                  // only the key that was sent
        // the keys AUTO does not govern leave it on
        store(true, FaldStarfieldSettings{});
        const ipc_json::JsonValue r = result(call("HDR", R"(,"enabled":true,"even":0.7,"strength":0.5,"target_sigma":1.5)"));
        CHECK(isBool(r, "auto", true));
        CHECK(isBool(r, "enabled", true));
        CHECK(stored(true).autoTune);
        CHECK(stored(true).targetSigma == 1.5f);
    }
    SUBCASE("refusals store nothing") {
        for (const char* key : { R"("keep_nits":60)", R"("even_reach":6)", R"("area_lo":30)", R"("area_hi":200)", R"("reach":3)" }) {
            CAPTURE(std::string(key));
            CHECK(errorOf(call("HDR", (std::string(R"(,"auto":true,"even":0.1,)") + key).c_str())) ==
                  "auto cannot be combined with keep_nits, even_reach, area_lo, area_hi or reach");
        }
        CHECK(errorOf(call("HDR", R"(,"auto":1)")) == "auto must be a boolean");
        CHECK(errorOf(call("HDR", R"(,"auto":"true")")) == "auto must be a boolean");
        CHECK(errorOf(call("HDR", R"(,"auto":false,"even":2)")) == "even must be 0..1");
        CHECK(errorOf(call("HDR", R"(,"auto":false,"area_lo":500)")) == "area_hi must be >= area_lo");
        CHECK(errorOf(call("HDR", "")).rfind("missing parameter: enabled, even, target_gain", 0) == 0u);
        checkState("HDR", true, v1, "auto", panelAuto, 25);
        CHECK(stored(true).even == 0.8f);
    }
    SUBCASE("the panel file goes away: the next state.get says fallback") {
        DeleteFileW(panel.path.c_str());
        checkState("HDR", true, v1, "fallback", v1, 12);
    }
}

TEST_CASE("Calibration pipe: calibration.enter clears HDR dgHotkeyOff and failed re-enter preserves active session") {
    ScopedTestIniGuard iniGuard;
    ArmedServer server(true);
    REQUIRE(server.window != nullptr);

    struct CalibTestCleanup {
        std::vector<MonitorSettings> savedSettings;
        bool oldHook = g_dwmHookMode.load();
        bool oldSdr = g_dwmHookSdrGamma22.load();
        bool oldStopped = g_userStopped.load();
        bool oldUserDg = g_userDesktopGammaMode.load();
        bool oldDg = g_desktopGammaMode.load();

        CalibTestCleanup() {
            std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
            savedSettings = g_gui.monitorSettings;
        }

        ~CalibTestCleanup() {
            // Ensure any active calibration session is exited cleanly without touching physical scanout.
            RoundTripPumped(R"({"method":"calibration.exit","params":{"restore_snapshot":false}})");
            {
                std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
                g_gui.monitorSettings = savedSettings;
            }
            g_dwmHookMode.store(oldHook);
            g_dwmHookSdrGamma22.store(oldSdr);
            g_userStopped.store(oldStopped);
            g_userDesktopGammaMode.store(oldUserDg);
            g_desktopGammaMode.store(oldDg);
            SetDwmSdrGammaSplicedLatchForTest(0);
            ResetCp4LiveForTest();
        }
    } cleanup;

    ResetCp4LiveForTest();
    // Pre-stage CP4 in Engaging with a simulated splice marker so calibration.enter #1 transitions
    // Engaging -> Disengaging (staying in Disengaging while marker is set) without any physical hook.
    SetDwmSdrGammaSplicedLatchForTest(12345);
    g_dwmHookMode.store(true);
    g_dwmHookSdrGamma22.store(true);
    Cp4LivePrepareForStart();
    REQUIRE(Cp4LiveStateNow() == Cp4LiveState::Engaging);
    g_dwmHookMode.store(false);

    constexpr int kHdrMon = 9;
    {
        std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
        g_gui.monitorSettings.assign(10, MonitorSettings{});
        MonitorSettings& hdrMs = g_gui.monitorSettings[kHdrMon];
        hdrMs.hdrMHC.enabled = false;
        hdrMs.hdrMHC.profileName.clear(); // zero physical MSCMS calls
        hdrMs.hdrMHC.desktopGammaEnabled = true;
        hdrMs.hdrMHC.dgHotkeyOff = true;  // leftover per-display hotkey OFF before calibration.enter
        hdrMs.sdrMHC.dgHotkeyOff = true;  // non-entered mode stays untouched
    }

    // 1. calibration.enter on HDR display clears hdrMHC.dgHotkeyOff (alongside desktopGammaEnabled)
    //    and establishes an active calibration session.
    {
        const std::string enter1 = RoundTripPumped(
            R"({"method":"calibration.enter","params":{"monitor":9,"mode":"HDR","dummy_icc_path":"first_session.icc","reason":"wave_enter_1"}})");
        CHECK(Contains(enter1, "\"ok\":true"));
        CHECK(Contains(enter1, "\"active\":true"));
        CHECK(Contains(enter1, "\"monitor\":9"));
        CHECK(Contains(enter1, "\"mode\":\"HDR\""));

        {
            std::lock_guard<std::mutex> lk(g_monitorSettingsMutex);
            CHECK_FALSE(g_gui.monitorSettings[kHdrMon].hdrMHC.desktopGammaEnabled);
            CHECK_FALSE(g_gui.monitorSettings[kHdrMon].hdrMHC.dgHotkeyOff);
        }
        REQUIRE(Cp4LiveStateNow() == Cp4LiveState::Disengaging);
    }

    // 2. Pre-flight failed re-enter (out-of-range monitor) preserves the active session and its fields.
    {
        const std::string badReenter = RoundTripPumped(
            R"({"method":"calibration.enter","params":{"monitor":99,"mode":"SDR","dummy_icc_path":"bad_preflight.icc"}})");
        CHECK(Contains(badReenter, "\"ok\":false"));

        const std::string status1 = RoundTrip(R"({"method":"calibration.status"})");
        CHECK(Contains(status1, "\"ok\":true"));
        CHECK(Contains(status1, "\"active\":true"));
        CHECK(Contains(status1, "\"monitor\":9"));
        CHECK(Contains(status1, "\"mode\":\"HDR\""));
        CHECK(Contains(status1, "\"dummy_icc_path\":\"first_session.icc\""));
        CHECK(Contains(status1, "\"corrections_reset\":true"));
    }

    // 3. Mid-DoEnterNeutral exception rollback (AFTER g_calib was overwritten with monitor=8, mode="SDR",
    //    dummy_icc_path="second_failed.icc"): clearing the test splice marker causes DisengageCp4LiveSync ->
    //    TickCp4LiveStateMachine to log "[SDR gamma 2.2] Disengaging -> Restoring", where ScopedCoutThrowOnSubstring
    //    throws std::ios_base::failure and exercises CalibActiveRollback directly.
    {
        SetDwmSdrGammaSplicedLatchForTest(0);
        std::string thrownReenter;
        {
            ScopedCoutThrowOnSubstring thrower("[SDR gamma 2.2]");
            thrownReenter = RoundTripPumped(
                R"({"method":"calibration.enter","params":{"monitor":8,"mode":"SDR","dummy_icc_path":"second_failed.icc","reason":"wave_enter_2"}})");
        }
        CHECK(Contains(thrownReenter, "\"ok\":false"));
        CHECK(Contains(thrownReenter, "exception:"));

        // Prior active calibration session MUST remain active with all prior fields intact!
        const std::string status2 = RoundTrip(R"({"method":"calibration.status"})");
        CHECK(Contains(status2, "\"ok\":true"));
        CHECK(Contains(status2, "\"active\":true"));
        CHECK(Contains(status2, "\"monitor\":9"));
        CHECK(Contains(status2, "\"mode\":\"HDR\""));
        CHECK(Contains(status2, "\"dummy_icc_path\":\"first_session.icc\""));
        CHECK(Contains(status2, "\"corrections_reset\":true"));
        CHECK_FALSE(Contains(status2, "second_failed.icc"));
    }

    // Cleanly exit calibration session and verify active becomes false.
    {
        const std::string exitReply = RoundTripPumped(
            R"({"method":"calibration.exit","params":{"restore_snapshot":false}})");
        CHECK(Contains(exitReply, "\"ok\":true"));
        const std::string statusAfter = RoundTrip(R"({"method":"calibration.status"})");
        CHECK(Contains(statusAfter, "\"active\":false"));
    }
}
