#include "doctest.h"
#include "shell_open.h"
#include "crash_handler.h"
#include "ipc_validate.h"
#include "dwm_hook_stability.h"

#include <windows.h>
#include <fstream>
#include <string>
#include <vector>

namespace {

struct ScopedTempDir {
    std::wstring path;
    explicit ScopedTempDir(const wchar_t* tag) {
        wchar_t base[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, base);
        wchar_t dir[MAX_PATH] = {};
        swprintf_s(dir, L"%sDesktopLUT_audit_%s_%lu\\", base, tag, GetCurrentProcessId());
        path = dir;
        CreateDirectoryW(path.c_str(), nullptr);
    }
    ~ScopedTempDir() {
        std::wstring pat = path + L"*";
        WIN32_FIND_DATAW fd{};
        HANDLE h = FindFirstFileW(pat.c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE) {
            do {
                if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
                std::wstring item = path + fd.cFileName;
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) RemoveDirectoryW(item.c_str());
                else DeleteFileW(item.c_str());
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
        RemoveDirectoryW(path.c_str());
    }
};

void WriteTinyFile(const std::wstring& path) {
    std::ofstream f(path, std::ios::binary);
    f << "x";
}

}  // namespace

TEST_CASE("shell_open::IsWebUrl allows clean http/https and rejects unsafe schemes or whitespace") {
    CHECK(IsWebUrl(L"https://github.com/example/repo"));
    CHECK(IsWebUrl(L"http://example.com/path?a=1"));
    CHECK(IsWebUrl(L"HTTPS://EXAMPLE.COM"));
    CHECK_FALSE(IsWebUrl(L""));
    CHECK_FALSE(IsWebUrl(L"https://"));
    CHECK_FALSE(IsWebUrl(L"http://"));
    CHECK_FALSE(IsWebUrl(L"https:///etc/passwd"));
    CHECK_FALSE(IsWebUrl(L"https://\\server\\share"));
    CHECK_FALSE(IsWebUrl(L"javascript:alert(1)"));
    CHECK_FALSE(IsWebUrl(L"file:///C:/Windows/System32/cmd.exe"));
    CHECK_FALSE(IsWebUrl(L"ms-msdt:/id"));
    CHECK_FALSE(IsWebUrl(L"ftp://example.com"));
    CHECK_FALSE(IsWebUrl(L"https://example.com/with space"));
    CHECK_FALSE(IsWebUrl(L"https://example.com/with\nnewline"));
}

TEST_CASE("crash_handler::PruneOldCrashDumps keeps newest 4 dumps and preserves unrelated files") {
    ScopedTempDir tmp(L"prune");
    const wchar_t* dumps[] = {
        L"DesktopLUT_20260101_000001_100.dmp",
        L"DesktopLUT_20260101_000002_100.dmp",
        L"DesktopLUT_20260101_000003_100.dmp",
        L"DesktopLUT_20260101_000004_100.dmp",
        L"DesktopLUT_20260101_000005_100.dmp",
        L"DesktopLUT_20260101_000006_100.dmp",
        L"DesktopLUT_20260101_000007_100.dmp",
    };
    for (const wchar_t* d : dumps) WriteTinyFile(tmp.path + d);
    WriteTinyFile(tmp.path + L"keep_me.txt");

    PruneOldCrashDumps(tmp.path.c_str());

    // Oldest 3 removed; newest 4 kept (room for the 5th being written)
    for (int i = 0; i < 3; ++i) {
        CHECK(GetFileAttributesW((tmp.path + dumps[i]).c_str()) == INVALID_FILE_ATTRIBUTES);
    }
    for (int i = 3; i < 7; ++i) {
        CHECK(GetFileAttributesW((tmp.path + dumps[i]).c_str()) != INVALID_FILE_ATTRIBUTES);
    }
    CHECK(GetFileAttributesW((tmp.path + L"keep_me.txt").c_str()) != INVALID_FILE_ATTRIBUTES);
}

TEST_CASE("ipc_val::ValidateLocalDiskPath validates files/dirs and rejects UNC/device/NUL paths") {
    ScopedTempDir tmp(L"ipcval");
    const std::wstring file = tmp.path + L"sample.cube";
    WriteTinyFile(file);

    std::wstring canon;
    std::string err;
    CHECK(ipc_val::ValidateLocalDiskPath(file, false, canon, err, "cube_path"));
    CHECK_FALSE(canon.empty());
    CHECK(ipc_val::ValidateLocalDiskPath(tmp.path, true, canon, err, "dir"));
    CHECK_FALSE(canon.empty());

    // File vs directory mismatch
    CHECK_FALSE(ipc_val::ValidateLocalDiskPath(tmp.path, false, canon, err, "cube_path"));
    CHECK_FALSE(ipc_val::ValidateLocalDiskPath(file, true, canon, err, "dir"));

    // Missing / empty / UNC / device / embedded NUL
    CHECK_FALSE(ipc_val::ValidateLocalDiskPath(L"", false, canon, err, "cube_path"));
    CHECK_FALSE(ipc_val::ValidateLocalDiskPath(L"\\\\attacker\\share\\evil.cube", false, canon, err, "cube_path"));
    CHECK_FALSE(ipc_val::ValidateLocalDiskPath(L"//attacker/share/evil.cube", false, canon, err, "cube_path"));
    CHECK_FALSE(ipc_val::ValidateLocalDiskPath(L"\\\\.\\pipe\\DesktopLUT.Calibration", false, canon, err, "cube_path"));
    CHECK_FALSE(ipc_val::ValidateLocalDiskPath(L"\\\\?\\C:\\Windows\\win.ini", false, canon, err, "cube_path"));
    std::wstring withNul = file;
    withNul.push_back(L'\0');
    withNul += L".txt";
    CHECK_FALSE(ipc_val::ValidateLocalDiskPath(withNul, false, canon, err, "cube_path"));
    CHECK_FALSE(ipc_val::ValidateLocalDiskPath(tmp.path + L"does_not_exist.cube", false, canon, err, "cube_path"));
}

TEST_CASE("DwmHookStability retries once on start failure, forgives healthy streak, and caps slow loops") {
    DwmHookStability st;
    CHECK(st.OnStartFailed() == HookStartFailAction::Retry);
    CHECK_FALSE(st.gaveUp);
    CHECK(st.OnStartFailed() == HookStartFailAction::FallBack);
    CHECK(st.gaveUp);

    st.OnStart();
    CHECK_FALSE(st.gaveUp);
    st.OnReinjected();
    CHECK(st.reinjects == 1);
    for (int i = 0; i < DwmHookStability::kHealthyTicksToForgive; ++i) st.OnHealthyTick();
    CHECK(st.reinjects == 0);

    // Slow loop: 6 detaches within 2 hours triggers fallback on the 6th
    uint64_t t = 1000000ull;
    for (int i = 0; i < DwmHookStability::kSlowLoopDetaches - 1; ++i) {
        CHECK_FALSE(st.OnDetach(t));
        t += 10ull * 60 * 1000;
    }
    CHECK(st.OnDetach(t));
    CHECK(st.gaveUp);
}
