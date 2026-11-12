// DesktopLUT DWM Hook - hook_log.h
// Logging function, macros, and common defines shared by all hook source files

#pragma once

#include <io.h>
#include <cstdio>
#include "../shared/dwm_hook_paths.h"

// Common defines
#define DITHER_GAMMA 2.2

// The hook folder (shared/dwm_hook_paths.h): taken from this DLL's own module path at the very start of
// DLL_PROCESS_ATTACH (DwmHookInitDirs), never from the environment — dwm.exe reads and writes only next to the DLL it
// was told to load (%ProgramData%\DesktopLUT, made and checked by the host). Static storage, no allocation (DllMain).
// Empty until then, or when the module path cannot be written in the ANSI code page: nothing is read or written then
// (AddLUTs fails on an empty folder, so the DLL refuses to load).
inline DwmHookDllDirs g_hookDirs = {};
inline void DwmHookInitDirs(HMODULE module)
{
	wchar_t wide[MAX_PATH] = {};
	const DWORD n = GetModuleFileNameW(module, wide, MAX_PATH);
	if (n == 0 || n >= MAX_PATH) return;
	char narrow[MAX_PATH] = {};
	BOOL lossy = FALSE;
	const int m = WideCharToMultiByte(CP_ACP, WC_NO_BEST_FIT_CHARS, wide, -1, narrow, (int)sizeof(narrow), NULL, &lossy);
	if (m <= 0 || lossy) return;
	DwmHookDllDirsFromModulePath(narrow, &g_hookDirs);
}
// "<folder>\<name>" in the root, luts\ or hook\ (out = "" when the folder is unknown).
inline bool DwmHookRootPathA(const char* name, char* out, size_t cb) { return DwmHookJoinA(out, cb, g_hookDirs.root, name); }
inline bool DwmHookStagePathA(const char* name, char* out, size_t cb) { return DwmHookJoinA(out, cb, g_hookDirs.stage, name); }
inline bool DwmHookWritePathA(const char* name, char* out, size_t cb) { return DwmHookJoinA(out, cb, g_hookDirs.write, name); }

#define RELEASE_IF_NOT_NULL(x) { if (x != NULL) { x->Release(); x = NULL; } }
#define _STRINGIFY(x) #x
#define STRINGIFY(x) _STRINGIFY(x)
#define MAX_LOG_FILE_SIZE (20 * 1024 * 1024)

// Log file path (lazily initialized)
inline const char* GetLogFilePath()
{
	static char path[MAX_PATH] = {0};
	if (path[0] == '\0')
	{
#ifdef DLUT_HOOK_TESTING   // the hook's sources compiled into the test exe: never the real hook's log
		ExpandEnvironmentStringsA("%TEMP%\\DesktopLUT_dwmhook_test.log", path, sizeof(path));
#else
		DwmHookWritePathA(DWM_HOOK_LOG_FILE_A, path, sizeof(path));   // hook\ (empty until DwmHookInitDirs: no log)
#endif
	}
	return path;
}

// Backstop against a log call that ends up in a per-present path (every open/append/close is synchronous
// I/O inside dwm.exe). Token bucket: a burst of kLogBurstLines (attach / injection diagnostics are kept
// whole), refilled at kLogLinesPerSecond; lines beyond that are counted and reported as one line when
// logging resumes.
constexpr double kLogBurstLines = 500.0;
constexpr double kLogLinesPerSecond = 20.0;

inline bool log_rate_allow(unsigned& suppressedOut)
{
	static SRWLOCK lock = SRWLOCK_INIT;
	static double tokens = kLogBurstLines;
	static unsigned long long lastTick = 0;
	static unsigned suppressed = 0;
	AcquireSRWLockExclusive(&lock);
	const unsigned long long now = GetTickCount64();
	if (lastTick != 0) {
		tokens += (double)(now - lastTick) * (kLogLinesPerSecond / 1000.0);
		if (tokens > kLogBurstLines) tokens = kLogBurstLines;
	}
	lastTick = now;
	bool allow = tokens >= 1.0;
	if (allow) {
		tokens -= 1.0;
		suppressedOut = suppressed;
		suppressed = 0;
	} else {
		suppressed++;
	}
	ReleaseSRWLockExclusive(&lock);
	return allow;
}

inline void log_to_file(const char* log_buf)
{
	unsigned suppressedLines = 0;
	if (!log_rate_allow(suppressedLines)) return;
	FILE* pFile = fopen(GetLogFilePath(), "a");
	if (pFile == NULL)
	{
		return;
	}
	fseek(pFile, 0, SEEK_END);
	long size = ftell(pFile);
	if (size > MAX_LOG_FILE_SIZE)
	{
		if (_chsize(_fileno(pFile), 0) == -1)
		{
			fclose(pFile);
			return;
		}
	}
	fseek(pFile, 0, SEEK_END);
	if (suppressedLines) fprintf(pFile, "(log rate limit: %u lines suppressed)\n", suppressedLines);
	fprintf(pFile, "%s\n", log_buf);
	fclose(pFile);
}

// Logging macros
#define __LOG_ONLY_ONCE(x, y) if (static bool first_log_##y = true) { log_to_file(x); first_log_##y = false; }
#define _LOG_ONLY_ONCE(x, y) __LOG_ONLY_ONCE(x, y)
#define LOG_ONLY_ONCE(x) _LOG_ONLY_ONCE(x, __COUNTER__)

#define EXECUTE_WITH_LOG(winapi_func_hr) \
	do { \
		HRESULT hr = (winapi_func_hr); \
		if (FAILED(hr)) \
		{ \
			std::stringstream ss; \
			ss << "ERROR AT LINE: " << __LINE__ << " HR: " << hr << " - DETAILS: "; \
			LPSTR error_message = nullptr; \
			DWORD fmtResult = FormatMessageA(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, \
				NULL, hr, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT), (LPSTR)&error_message, 0, NULL); \
			ss << ((fmtResult > 0 && error_message) ? error_message : "(FormatMessage failed)"); \
			if (error_message) LocalFree(error_message); \
			log_to_file(ss.str().c_str()); \
			throw std::exception(ss.str().c_str()); \
		} \
	} while (false);

#define EXECUTE_D3DCOMPILE_WITH_LOG(winapi_func_hr, error_interface) \
	do { \
		HRESULT hr = (winapi_func_hr); \
		if (FAILED(hr)) \
		{ \
			std::stringstream ss; \
			ss << "ERROR AT LINE: " << __LINE__ << " HR: " << hr << " - DETAILS: "; \
			LPSTR error_message = nullptr; \
			DWORD fmtResult = FormatMessageA(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, \
				NULL, hr, MAKELANGID(LANG_NEUTRAL, SUBLANG_DEFAULT), (LPSTR)&error_message, 0, NULL); \
			ss << ((fmtResult > 0 && error_message) ? error_message : "(FormatMessage failed)"); \
			if (error_interface) { \
				ss << " - DX COMPILE ERROR: " << (char*)error_interface->GetBufferPointer(); \
				error_interface->Release(); \
			} \
			if (error_message) LocalFree(error_message); \
			log_to_file(ss.str().c_str()); \
			throw std::exception(ss.str().c_str()); \
		} \
	} while (false);

#define LOG_ADDRESS(prefix_message, address) \
	{ \
		std::stringstream ss; \
		ss << prefix_message << " 0x" << std::setw(sizeof(address) * 2) << std::setfill('0') << std::hex << (UINT_PTR)address; \
		log_to_file(ss.str().c_str()); \
	}
