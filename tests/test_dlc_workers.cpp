#include "doctest.h"
#include "dlc/dlc_live.h"
#include "dlc/dlc_scan.h"

#include <windows.h>
#include <atomic>
#include <cstdio>
#include <fstream>
#include <memory>
#include <string>

// ============================================================================
// DLC's two workers (src/dlc/dlc_scan.cpp: folder scan + patch metrics; src/dlc/dlc_live.cpp: the run watch +
// record charts) start on first use, from any thread: a scan request, or the interface drawing a record. The app
// stops them in ui::Shutdown. A process that never did ended in std::terminate at exit (the joinable std::thread's
// static destructor): every UI shot case passed, then the process exited 0xC0000409, FAST_FAIL_FATAL_APP_EXIT
// (2026-10-20). Each module now joins its worker at its own teardown too.
// ============================================================================

namespace {

constexpr const wchar_t* kProbeEnv = L"DLUT_DLC_EXIT_PROBE";

bool ProbeRequested() { return GetEnvironmentVariableW(kProbeEnv, nullptr, 0) != 0; }

// doctest cannot print a shared_ptr to a vector: check the answer's presence as a bool.
template <class T> bool Loaded(const std::shared_ptr<T>& p) { return p != nullptr; }

// A run folder that does not exist: the workers answer with an empty patch list / charts that are not present.
std::wstring MissingRun() {
    wchar_t base[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, base);
    return std::wstring(base) + L"dlut_dlc_workers_" + std::to_wstring(GetCurrentProcessId()) + L"\\runs\\missing";
}

// Polls until the workers have answered for `run` (both lists cached). A bound for a failure, not a timing test.
bool WaitAnswered(const std::wstring& run, bool scanner, bool watcher) {
    for (int i = 0; i < 3000; i++) {
        if ((!scanner || dlc::Patches(run)) && (!watcher || dlc::RunCharts(run))) return true;
        Sleep(10);
    }
    return false;
}

}  // namespace

// Run only by the case below, in a child process: starts both workers the way the interface does, waits until they
// are parked (as in the crash dump: the scan worker waiting on its condition variable) and returns without stopping
// them. The process exit is what is tested.
TEST_CASE("dlc workers: exit probe (child process of the next case)") {
    if (!ProbeRequested()) return;
    const std::wstring run = MissingRun();
    dlc::RequestScan(L"", {});
    dlc::WatchLive(L"");
    CHECK_FALSE(Loaded(dlc::Patches(run)));     // queued: the scan worker loads it
    CHECK_FALSE(Loaded(dlc::RunCharts(run)));   // queued: the watcher loads it
    REQUIRE(WaitAnswered(run, true, true));
}

TEST_CASE("dlc workers: a process that leaves them running exits cleanly") {
    if (ProbeRequested()) return;   // the child runs only the probe
    wchar_t exe[MAX_PATH] = {};
    REQUIRE(GetModuleFileNameW(nullptr, exe, MAX_PATH) > 0);
    std::wstring cmd = L"\"" + std::wstring(exe) + L"\" \"-tc=dlc workers: exit probe*\"";
    SECURITY_ATTRIBUTES sa = { sizeof(sa), nullptr, TRUE };
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                             OPEN_EXISTING, 0, nullptr);
    REQUIRE(nul != INVALID_HANDLE_VALUE);
    STARTUPINFOW si = { sizeof(si) };
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = si.hStdOutput = si.hStdError = nul;
    PROCESS_INFORMATION pi = {};
    SetEnvironmentVariableW(kProbeEnv, L"1");   // inherited by the child only: cleared again at once
    const BOOL started = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr,
                                        nullptr, &si, &pi);
    SetEnvironmentVariableW(kProbeEnv, nullptr);
    CloseHandle(nul);
    REQUIRE(started);
    const DWORD wait = WaitForSingleObject(pi.hProcess, 60000);
    if (wait != WAIT_OBJECT_0) TerminateProcess(pi.hProcess, 1);   // hung at exit: our own child only
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    CHECK(wait == WAIT_OBJECT_0);
    char hex[16];
    snprintf(hex, sizeof(hex), "0x%08lX", code);
    INFO("child exit code " << hex << " (0xC0000409 = std::terminate at exit, 1 = a failed probe check)");
    CHECK(code == 0);
}

TEST_CASE("dlc workers: a stop is final, a test reset starts them again") {
    if (ProbeRequested()) return;
    const std::wstring run = MissingRun();
    dlc::ResetScannerForTest();
    dlc::ResetLiveWatchForTest();

    CHECK_FALSE(Loaded(dlc::Patches(run)));
    CHECK_FALSE(Loaded(dlc::RunCharts(run)));
    REQUIRE(WaitAnswered(run, true, true));
    CHECK(dlc::Patches(run)->empty());
    CHECK_FALSE(dlc::RunCharts(run)->present);

    // The app's shutdown: the workers are joined and nothing starts them again (what was loaded stays readable).
    dlc::StopScanner();
    dlc::StopLiveWatch();
    const std::wstring other = run + L"2";
    CHECK(dlc::RequestScan(L"", {}) == 0);
    CHECK_FALSE(Loaded(dlc::Patches(other)));
    CHECK_FALSE(Loaded(dlc::RunCharts(other)));
    CHECK(Loaded(dlc::Patches(run)));

    // A test reset forgets what was loaded and lets the next call start a new worker.
    dlc::ResetScannerForTest();
    dlc::ResetLiveWatchForTest();
    CHECK_FALSE(Loaded(dlc::Patches(run)));
    CHECK_FALSE(Loaded(dlc::RunCharts(run)));
    REQUIRE(WaitAnswered(run, true, true));
    CHECK(dlc::RequestScan(L"", {}) != 0);
    dlc::ResetScannerForTest();
    dlc::ResetLiveWatchForTest();
}

// ============================================================================
// The DIP alone (dlc::RequestDipRefresh, dlc::SeedPrimedDip, dlc::CurrentDip): the refresh trim re-reads
// dip_store.json on every display change. It used to ask for a full scan, which lists every runs\* and results\*
// folder (hundreds) at startup, minimized, and on every refresh switch. A DIP-only refresh reads that one file and
// leaves the full scan's snapshot (Current) alone; the startup read is a seed, so a later full scan of the same file
// does not resolve every display again.
// ============================================================================

namespace {

std::wstring DipFixtureDir(const wchar_t* tag) {
    wchar_t base[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, base);
    const std::wstring dir = std::wstring(base) + L"dlut_dlc_dip_" + tag + L"_" + std::to_wstring(GetCurrentProcessId());
    CreateDirectoryW(dir.c_str(), nullptr);
    return dir;
}

void WriteText(const std::wstring& path, const std::string& text) {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    f << text;
}

void RemoveDipFixture(const std::wstring& dir) {
    DeleteFileW((dir + L"\\dip_store.json").c_str());
    DeleteFileW((dir + L"\\calibration_profile.yaml").c_str());
    RemoveDirectoryW(dir.c_str());
}

// The worker runs one job at a time, a patch list after every scan and DIP refresh asked for before it: once a patch
// list asked for now is in, every earlier job (and its listener call) is done.
bool DrainWorker() {
    static int n = 0;
    return WaitAnswered(MissingRun() + L"_drain" + std::to_wstring(++n), true, false);
}

bool WaitDip(uint64_t seq) {
    for (int i = 0; i < 3000; i++) {
        if (dlc::CurrentDip()->refresh >= seq) return DrainWorker();
        Sleep(10);
    }
    return false;
}

bool WaitScan(uint64_t seq) {
    for (int i = 0; i < 3000; i++) {
        if (dlc::Current()->request >= seq) return DrainWorker();
        Sleep(10);
    }
    return false;
}

std::atomic<int> g_dipCalls{ 0 };
void CountDipCalls() {
    g_dipCalls = 0;
    dlc::SetDipListener([] { g_dipCalls++; });
}

constexpr const char* kDipA = "{\"displays\": {}}";
constexpr const char* kDipB = "{\"displays\": {}, \"schema\": 2}";

}  // namespace

TEST_CASE("dlc workers: a DIP-only refresh reads dip_store.json and never the full scan") {
    if (ProbeRequested()) return;
    dlc::ResetScannerForTest();
    CountDipCalls();
    const std::wstring dir = DipFixtureDir(L"refresh");
    DeleteFileW((dir + L"\\dip_store.json").c_str());
    const std::shared_ptr<const dlc::Data> before = dlc::Current();

    // No file yet: published (the first publish counts with no seed), nothing found.
    uint64_t seq = dlc::RequestDipRefresh(dir, {});
    REQUIRE(seq != 0);
    REQUIRE(WaitDip(seq));
    CHECK(g_dipCalls.load() == 1);
    CHECK(dlc::NormPath(dlc::CurrentDip()->folder) == dlc::NormPath(dir));
    CHECK_FALSE(dlc::CurrentDip()->found);
    CHECK(dlc::CurrentDip()->hash == 0);

    // The file appears: the listener hears of it.
    WriteText(dir + L"\\dip_store.json", kDipA);
    REQUIRE(WaitDip(seq = dlc::RequestDipRefresh(dir, {})));
    CHECK(g_dipCalls.load() == 2);
    CHECK(dlc::CurrentDip()->found);
    const uint64_t hashA = dlc::CurrentDip()->hash;
    CHECK(hashA != 0);

    // Read again, unchanged: silent. Found through the candidates (the same folder): silent too.
    REQUIRE(WaitDip(seq = dlc::RequestDipRefresh(dir, {})));
    CHECK(g_dipCalls.load() == 2);
    WriteText(dir + L"\\calibration_profile.yaml", "display: x\n");
    REQUIRE(WaitDip(seq = dlc::RequestDipRefresh(L"", { dir + L"\\missing", dir })));
    CHECK(g_dipCalls.load() == 2);
    CHECK(dlc::NormPath(dlc::CurrentDip()->folder) == dlc::NormPath(dir));

    // The file changes: heard.
    WriteText(dir + L"\\dip_store.json", kDipB);
    REQUIRE(WaitDip(seq = dlc::RequestDipRefresh(dir, {})));
    CHECK(g_dipCalls.load() == 3);
    CHECK(dlc::CurrentDip()->hash != hashA);

    // A folder that is not there is no folder (as a full scan sees it): heard, nothing found.
    REQUIRE(WaitDip(seq = dlc::RequestDipRefresh(dir + L"\\missing", {})));
    CHECK(g_dipCalls.load() == 4);
    CHECK(dlc::CurrentDip()->folder.empty());
    CHECK_FALSE(dlc::CurrentDip()->found);

    // The full scan's snapshot was never touched: no scan ran, the interface sees none.
    CHECK(dlc::Current() == before);
    CHECK(dlc::Current()->request == 0);
    CHECK(dlc::Current()->folder.empty());

    dlc::ResetScannerForTest();
    RemoveDipFixture(dir);
}

TEST_CASE("dlc workers: the startup seed is the baseline a later full scan is compared with") {
    if (ProbeRequested()) return;
    dlc::ResetScannerForTest();
    CountDipCalls();
    const std::wstring dir = DipFixtureDir(L"seed");
    WriteText(dir + L"\\dip_store.json", kDipA);

    dlc::DipStoreData data;
    uint64_t hash = 0;
    REQUIRE(dlc::ReadDipStore(dir, data, hash));
    dlc::SeedPrimedDip(dir, true, data, hash);
    CHECK(g_dipCalls.load() == 0);                                   // a seed is the caller's own read: never heard
    CHECK(dlc::CurrentDip()->found);
    CHECK(dlc::CurrentDip()->hash == hash);
    CHECK(dlc::CurrentDip()->refresh == 0);
    CHECK(dlc::Current()->request == 0);                      // no scan ran

    // The DLC tab's full scan reads the same file: no spurious reconcile.
    uint64_t seq = dlc::RequestScan(dir, {});
    REQUIRE(WaitScan(seq));
    CHECK(g_dipCalls.load() == 0);
    CHECK(dlc::Current()->request == seq);
    CHECK(dlc::CurrentDip()->hash == hash);

    // The file changes: the next full scan is heard and publishes the DIP.
    WriteText(dir + L"\\dip_store.json", kDipB);
    REQUIRE(WaitScan(seq = dlc::RequestScan(dir, {})));
    CHECK(g_dipCalls.load() == 1);
    CHECK(dlc::CurrentDip()->found);
    CHECK(dlc::CurrentDip()->hash != hash);
    CHECK(dlc::CurrentDip()->hash == dlc::Current()->dipHash);

    // A seed after a publish is older than what the worker read: ignored.
    dlc::SeedPrimedDip(L"", false, dlc::DipStoreData(), 0);
    CHECK(dlc::CurrentDip()->found);

    // A full scan asked for with a DIP refresh answers it, whichever the worker takes first.
    const uint64_t dipSeq = dlc::RequestDipRefresh(dir, {});
    seq = dlc::RequestScan(dir, {});
    REQUIRE(WaitScan(seq));
    REQUIRE(WaitDip(dipSeq));
    CHECK(g_dipCalls.load() == 1);

    dlc::ResetScannerForTest();
    RemoveDipFixture(dir);
}

TEST_CASE("dlc workers: a test reset forgets the DIP snapshot and the seed") {
    if (ProbeRequested()) return;
    dlc::ResetScannerForTest();
    CountDipCalls();
    const std::wstring dir = DipFixtureDir(L"reset");
    WriteText(dir + L"\\dip_store.json", kDipA);
    REQUIRE(WaitDip(dlc::RequestDipRefresh(dir, {})));
    CHECK(g_dipCalls.load() == 1);
    CHECK(dlc::CurrentDip()->found);

    dlc::ResetScannerForTest();
    CHECK(dlc::CurrentDip()->folder.empty());
    CHECK_FALSE(dlc::CurrentDip()->found);
    CHECK(dlc::CurrentDip()->hash == 0);
    CHECK(dlc::CurrentDip()->refresh == 0);

    // The listener went with it, and a seed is accepted again (nothing published since the reset).
    dlc::DipStoreData data;
    uint64_t hash = 0;
    REQUIRE(dlc::ReadDipStore(dir, data, hash));
    dlc::SeedPrimedDip(dir, true, data, hash);
    CHECK(dlc::CurrentDip()->hash == hash);
    const uint64_t seq = dlc::RequestDipRefresh(dir, {});
    CHECK(seq == 1);                                          // the request numbers start again
    REQUIRE(WaitDip(seq));
    CHECK(g_dipCalls.load() == 1);

    // After a stop nothing is asked for.
    dlc::StopScanner();
    CHECK(dlc::RequestDipRefresh(dir, {}) == 0);
    dlc::ResetScannerForTest();
    RemoveDipFixture(dir);
}
