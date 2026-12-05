// DesktopLUT - crash_handler.cpp
// See crash_handler.h.

#include "crash_handler.h"

#include <windows.h>
#include <dbghelp.h>

#include <algorithm>
#include <atomic>
#include <csignal>
#include <cstdlib>
#include <exception>
#include <string>
#include <vector>

#pragma comment(lib, "Dbghelp.lib")

namespace {

constexpr size_t kMaxDumpsKept = 5;
constexpr size_t kMaxPruneNames = 64;
std::atomic<bool> g_dumpWritten{ false };   // one dump per process: the first failure is the cause
wchar_t g_dumpDir[MAX_PATH] = {};           // pre-computed at install time (no heap allocs in crash handler)

struct DumpRequest {
    EXCEPTION_POINTERS* ep = nullptr;
    DWORD threadId = 0;
};
DumpRequest g_dumpReq = {};

void InitDumpDirectory() {
    wchar_t exePath[MAX_PATH] = {};
    const DWORD len = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) return;
    wchar_t* lastSlash = nullptr;
    for (wchar_t* p = exePath; *p; ++p) {
        if (*p == L'\\' || *p == L'/') lastSlash = p;
    }
    if (lastSlash) *(lastSlash + 1) = L'\0';
    else exePath[0] = L'\0';
    // Reserve headroom for "DesktopLUT_YYYYMMDD_HHMMSS_4294967295.dmp" (~44 chars) so dump formatting
    // never truncates or aborts inside the crash handler.
    constexpr size_t kMinFileHeadroom = 48;
    const size_t baseLen = wcslen(exePath) + wcslen(L"crashdumps\\");
    if (baseLen + kMinFileHeadroom < MAX_PATH) {
        const int n = _snwprintf_s(g_dumpDir, _countof(g_dumpDir), _TRUNCATE, L"%scrashdumps\\", exePath);
        if (n <= 0 || (size_t)n >= _countof(g_dumpDir)) g_dumpDir[0] = L'\0';
    }
}

bool IsPlainDirectoryOrMissing(const wchar_t* dir) {
    const DWORD attrs = GetFileAttributesW(dir);
    if (attrs == INVALID_FILE_ATTRIBUTES) return true;
    return (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0 && (attrs & FILE_ATTRIBUTE_REPARSE_POINT) == 0;
}

// Keep the newest kMaxDumpsKept - 1 existing dumps, so the one about to be written makes
// kMaxDumpsKept. Names sort chronologically (DesktopLUT_YYYYMMDD_HHMMSS_pid.dmp).
// Stack-only: zero heap allocations during crash handling; uses _snwprintf_s(..., _TRUNCATE)
// so an overly long path never trips our own InvalidParameterHandler.
void PruneOldDumps(const wchar_t* dir) {
    if (!dir || dir[0] == L'\0') return;
    const size_t dirLen = wcslen(dir);
    if (dirLen + wcslen(L"DesktopLUT_*.dmp") + 1 > MAX_PATH) return;
    wchar_t pattern[MAX_PATH] = {};
    const int pn = _snwprintf_s(pattern, _countof(pattern), _TRUNCATE, L"%sDesktopLUT_*.dmp", dir);
    if (pn <= 0 || (size_t)pn >= _countof(pattern)) return;

    wchar_t names[kMaxPruneNames][64] = {};
    size_t count = 0;
    WIN32_FIND_DATAW fd{};
    HANDLE f = FindFirstFileW(pattern, &fd);
    if (f == INVALID_HANDLE_VALUE) return;
    do {
        if (fd.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) continue;
        if (count < kMaxPruneNames && wcslen(fd.cFileName) < 64) {
            wcscpy_s(names[count], fd.cFileName);
            count++;
        }
    } while (FindNextFileW(f, &fd));
    FindClose(f);

    // Simple insertion sort (lexicographical == chronological)
    for (size_t i = 1; i < count; ++i) {
        wchar_t key[64];
        wcscpy_s(key, names[i]);
        size_t j = i;
        while (j > 0 && wcscmp(names[j - 1], key) > 0) {
            wcscpy_s(names[j], names[j - 1]);
            --j;
        }
        wcscpy_s(names[j], key);
    }
    const size_t removeCount = (count >= kMaxDumpsKept) ? (count - (kMaxDumpsKept - 1)) : 0;
    for (size_t i = 0; i < removeCount; ++i) {
        if (dirLen + wcslen(names[i]) + 1 > MAX_PATH) continue;
        wchar_t full[MAX_PATH] = {};
        const int fn = _snwprintf_s(full, _countof(full), _TRUNCATE, L"%s%s", dir, names[i]);
        if (fn > 0 && (size_t)fn < _countof(full)) DeleteFileW(full);
    }
}

DWORD WINAPI WriteDumpThread(LPVOID param) {
    const DumpRequest* req = static_cast<const DumpRequest*>(param);
    if (g_dumpDir[0] == L'\0') return 1;
    if (!IsPlainDirectoryOrMissing(g_dumpDir)) return 1;
    CreateDirectoryW(g_dumpDir, nullptr);
    if (!IsPlainDirectoryOrMissing(g_dumpDir)) return 1;
    PruneOldDumps(g_dumpDir);

    SYSTEMTIME st = {};
    GetLocalTime(&st);
    wchar_t path[MAX_PATH] = {};
    const int n = _snwprintf_s(path, _countof(path), _TRUNCATE,
                               L"%sDesktopLUT_%04u%02u%02u_%02u%02u%02u_%lu.dmp",
                               g_dumpDir,
                               (unsigned)st.wYear, (unsigned)st.wMonth, (unsigned)st.wDay,
                               (unsigned)st.wHour, (unsigned)st.wMinute, (unsigned)st.wSecond,
                               GetCurrentProcessId());
    if (n <= 0 || (size_t)n >= _countof(path)) {
        return 1;
    }

    HANDLE file = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                              FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (file == INVALID_HANDLE_VALUE) return 1;

    MINIDUMP_EXCEPTION_INFORMATION mei = {};
    mei.ThreadId = req->threadId;
    mei.ExceptionPointers = req->ep;
    mei.ClientPointers = FALSE;
    const MINIDUMP_TYPE type = (MINIDUMP_TYPE)(MiniDumpWithIndirectlyReferencedMemory |
                                               MiniDumpWithThreadInfo |
                                               MiniDumpWithUnloadedModules |
                                               MiniDumpWithHandleData);
    BOOL ok = MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), file, type,
                                req->ep ? &mei : nullptr, nullptr, nullptr);
    CloseHandle(file);
    if (!ok) DeleteFileW(path);
    return ok ? 0 : 1;
}

// Written from a fresh thread: a stack overflow leaves the faulting thread no stack to run
// MiniDumpWriteDump on, and the dump then also shows the faulting thread in its true state.
void WriteDump(EXCEPTION_POINTERS* ep) {
    if (g_dumpWritten.exchange(true)) return;
    g_dumpReq.ep = ep;
    g_dumpReq.threadId = GetCurrentThreadId();
    HANDLE t = CreateThread(nullptr, 256 * 1024, WriteDumpThread, &g_dumpReq, 0, nullptr);
    if (t) {
        WaitForSingleObject(t, 60000);
        CloseHandle(t);
    }
}

LONG WINAPI UnhandledExceptionHandler(EXCEPTION_POINTERS* ep) {
    WriteDump(ep);
    return EXCEPTION_CONTINUE_SEARCH;   // still let Windows Error Reporting see the crash
}

// No EXCEPTION_POINTERS outside an SEH filter: raise one so the dump carries a real context.
void DumpWithContext(DWORD code) {
    __try {
        RaiseException(code, EXCEPTION_NONCONTINUABLE, 0, nullptr);
    } __except (WriteDump(GetExceptionInformation()), EXCEPTION_EXECUTE_HANDLER) {
    }
}

void TerminateHandler() {
    DumpWithContext(0xE0D1D7E0);   // "terminate": uncaught C++ exception / joinable std::thread dtor
    std::abort();
}

void InvalidParameterHandler(const wchar_t*, const wchar_t*, const wchar_t*, unsigned int, uintptr_t) {
    DumpWithContext(0xE0D1D7E1);   // CRT invalid parameter
    std::abort();
}

void PureCallHandler() {
    DumpWithContext(0xE0D1D7E2);   // pure virtual call
    std::abort();
}

// MSVC keeps std::set_terminate per THREAD, so the handler above covers only the thread that
// installs it. std::terminate's default ends in abort() -> SIGABRT, whose handler is
// process-wide: this catches an uncaught exception / joinable std::thread destructor on the
// render, pipe, whitelist or any other thread.
void AbortSignalHandler(int) {
    DumpWithContext(0xE0D1D7E3);
}

}  // namespace

void PruneOldCrashDumps(const wchar_t* dir) {
    if (dir && *dir) PruneOldDumps(dir);
}

void InstallCrashHandler() {
    InitDumpDirectory();
    SetUnhandledExceptionFilter(UnhandledExceptionHandler);
    std::set_terminate(TerminateHandler);
    signal(SIGABRT, AbortSignalHandler);
    _set_invalid_parameter_handler(InvalidParameterHandler);
    _set_purecall_handler(PureCallHandler);
}
