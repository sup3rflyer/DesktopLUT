/*
 * Copyright (C) 2021 ledoge
 * Modifications Copyright (C) 2026 Eduu
 *
 * This program is free software: you can redistribute it and/or modify...
 */
#include "pch.h"
#include "dwm_hook_config.h"
#include "dwm_hook_host_alive.h"
#include "dwm_hook_unload.h"
#include "dwm_hook_security.h"   // explicit descriptors for heartbeat and unload events (stack-built: DllMain)
#include "dwm_hook_scan.h"       // shared AOB matcher and RIP-relative registry-global derivation
#include "hook_log.h"
#include "hook_lut.h"
#include "hook_render.h"
#include "hook_fald.h"

#include <io.h>
#include <string>
#include <sstream>
#include <atomic>
#include <iostream>
#include <iomanip>
#include <cmath>
#include <clocale>
#include <cstring>
#pragma comment (lib, "d3d11.lib")
#pragma comment (lib, "dxgi.lib")
#pragma comment (lib, "uuid.lib")
#pragma comment (lib, "dxguid.lib")


#pragma intrinsic(_ReturnAddress)


void* get_relative_address(void* instruction_address, int offset, int instruction_size)
{
	int relative_offset = *(int*)((unsigned char*)instruction_address + offset);

	return (unsigned char*)instruction_address + instruction_size + relative_offset;
}


// The AOB pattern tables live in shared/dwm_hook_patterns.h (one source for this scan and the host's offline scan:
// src/dwmcore_scan.*). The struct offsets and vtable indices below stay here.
#include "dwm_hook_patterns.h"

const int IOverlaySwapChain_IDXGISwapChain_offset = -0x118;

extern const int COverlayContext_DeviceClipBox_offset = -0x120;

const int IOverlaySwapChain_HardwareProtected_offset = -0xbc;

const int IOverlaySwapChain_IDXGISwapChain_offset_w11 = 0xE0;

int COverlayContext_DeviceClipBox_offset_w11 = 0x466C;

const int IOverlaySwapChain_HardwareProtected_offset_w11 = -0x144;


const int IOverlaySwapChain_IDXGISwapChain_offset_w11_24h2 = 0x108;

int COverlayContext_DeviceClipBox_offset_w11_24h2 = 0x53E8;

const int IOverlaySwapChain_HardwareProtected_offset_w11_24h2 = 0x64;


int COverlayContext_DeviceClipBox_offset_w11_25h2 = 0x7698;

const int IOverlaySwapChain_HardwareProtected_offset_w11_25h2 = 0x4C;


const int IOverlaySwapChain_GetSwapChain_vtable_offset_w11_25h2 = 0x108;


bool isWindows11 = false;
bool isWindows11_24h2 = false;
bool isWindows11_25h2 = false;


static int* g_pOverlayTestMode = NULL;
static int* g_pDisableIndependentFlip = NULL;
static int g_savedOverlayTestMode = 0;
static int g_savedDisableIndependentFlip = 0;
static bool g_overlayTestModePatched = false;
static bool g_disableIndependentFlipPatched = false;
// Hook level controls which hooks are activated. Default 4.
// Overridable via DesktopLUT_HookLevel.flag file content (0-5).
// 0=none (inert diagnostic), 1=Present only, 2=+IsCandidateDirectFlip,
// 3=+fallback DirectFlip hooks, 4=+OverlayTestMode=5 +OverlaysEnabled (inline-patch
// TRUE on 25H2 together with DisableIndependentFlip=1, MinHook on older builds),
// 5=force OverlaysEnabled via MinHook (UNSAFE on 25H2+). Optional letters after the
// digit select the level-4 writes individually — see g_l4* below.
static int g_hookLevel = 4;
// Level-4 sub-selection (diagnostic bisect). Flag file may carry letters after the
// digit: 'o' = OverlayTestMode=5, 'd' = DisableIndependentFlip=1, 'e' = the
// OverlaysEnabled "mov al,1; ret" (force TRUE) inline patch on 25H2.
// "4" alone (or no letters) = production = all three ("4ode").
//
// History (2026-09-06, HANDOFF_HAGS_FLIPQUEUE_2026-09-06.md §9–10): with
// Hardware-Accelerated GPU Scheduling on (WDDM hardware flip queue), mpv composed
// through DWM paces badly (display-resample vsync-jitter 0.13–0.6, hundreds of
// two-vsync glass holds/min). A per-write bisect first blamed the force-TRUE patch,
// because "4od" gave clean numbers — but on 25H2 an un-forced OverlaysEnabled lets
// any full-monitor window BYPASS DWM composition (PresentMon still reports
// "Composed: Flip"; the LUT visibly stops applying on maximize/fullscreen). Windowed
// mpv with this DLL fully inert, and fullscreen mpv with all patches but no LUT
// draw ('n'), pace just as badly: DWM compositing this client under the HAGS flip
// queue is bad by itself and the hook cannot fix it. So the TRUE patch stays
// (LUT coverage). "4od" remains an opt-in bypass for a client that applies the cube
// itself (e.g. mpv --target-lut) and wants Independent-Flip-class pacing.
static bool g_l4OverlayTestMode = true;
static bool g_l4DisableIFlip = true;
static bool g_l4OverlaysEnabledForceTrue = true;
// Diagnostic only ('n' letter): keep every hook/patch installed but make the Present hook
// a pure pass-through (no LUT draw). Separates "DWM composing the client under HAGS" from
// "the LUT pass inside DWM's present".
static bool g_diagNoLutDraw = false;
// HKLM\SYSTEM\CurrentControlSet\Control\GraphicsDrivers\HwSchMode at injection
// (2 = HAGS on, 1 = off, -1 = unreadable). Logged for diagnosis; see
// HANDOFF_HAGS_FLIPQUEUE_2026-09-06.md.
static int g_hwSchMode = -1;
// Saved original bytes for OverlaysEnabled inline-patch (restored on detach)
static unsigned char g_overlaysEnabledOrigBytes[17] = {0};
static unsigned char* g_overlaysEnabledPatchAddr = NULL;
// --- Registry-backed DWM globals: located by value name, never by fixed offset ---
//
// m_dwOverlayTestMode and m_fDisableIndependentFlip are neighbours in
// CCommonRegistryData, but their spacing is NOT stable: dwmcore 10.0.26100.9168
// inserted a 4-byte field between them (0x14 -> 0x18). A fixed-offset guess then
// writes 1 to an unrelated field while still reporting success, which leaves
// independent flip live *and* patches OverlaysEnabled to return TRUE — DWM then
// composites through real overlay planes with OverlayTestMode=5 active and paints
// its debug tint (cyan/magenta/yellow) over the whole desktop.
//
// Registry *value names* are stable across builds where struct offsets are not,
// so both globals are resolved by finding their name string and following the
// store that consumes the registry read:
//     lea  r8, [rip+<L"OverlayTestMode">]   ; 48/4C 8D /r  mod=00 rm=101
//     call [rip+<registry read helper>]
//     mov  dword ptr [rip+<global>], eax    ; 89 /r       mod=00 rm=101

static int* DeriveRegistryGlobalInner(const unsigned char* modBase, size_t modSize,
                                      const unsigned char* nameUtf16, size_t nameBytes)
{
	size_t rva = 0;
	if (!dwm_scan::DeriveRegistryGlobalRva(modBase, modSize, nameUtf16, nameBytes, rva))
		return NULL;
	return (int*)(modBase + rva);
}

static int* DeriveRegistryGlobal(const unsigned char* modBase, size_t modSize,
                                 const unsigned char* nameUtf16, size_t nameBytes)
{
	int* result = NULL;
	__try { result = DeriveRegistryGlobalInner(modBase, modSize, nameUtf16, nameBytes); }
	__except (EXCEPTION_EXECUTE_HANDLER) { result = NULL; }
	return result;
}

// Publish m_fDisableIndependentFlip to g_pDisableIndependentFlip, or leave it NULL.
// NULL is the safe outcome: OverlaysEnabled is then patched to return FALSE, which
// forces composition instead of trusting a write we could not verify.
static void ResolveDisableIndependentFlip(const unsigned char* modBase, size_t modSize,
                                          int* overlayTestMode)
{
	static const wchar_t kOtmName[] = L"OverlayTestMode";
	static const wchar_t kDifName[] = L"DisableIndependentFlip";

	// Cross-check the technique on this build before trusting it: derive
	// m_dwOverlayTestMode by name and require it to land on the same address the
	// OverlaysEnabled AOB already produced. Two independent methods agreeing is
	// what licenses us to apply the same derivation to the sibling field.
	int* otmByName = DeriveRegistryGlobal(modBase, modSize,
		(const unsigned char*)kOtmName, sizeof(kOtmName));
	if (otmByName == NULL || otmByName != overlayTestMode) {
		log_to_file("DisableIndependentFlip: name-derivation cross-check FAILED — leaving unpatched");
		return;
	}

	int* dif = DeriveRegistryGlobal(modBase, modSize,
		(const unsigned char*)kDifName, sizeof(kDifName));
	if (dif == NULL) {
		log_to_file("DisableIndependentFlip: value name not found — leaving unpatched");
		return;
	}

	// Plausibility: same registry-data struct, and DWORD-aligned.
	INT_PTR delta = (INT_PTR)((const unsigned char*)dif - (const unsigned char*)overlayTestMode);
	INT_PTR absDelta = delta < 0 ? -delta : delta;
	if (absDelta > 0x200 || ((ULONG_PTR)dif & 3) != 0) {
		char msg[160];
		snprintf(msg, sizeof(msg),
			"DisableIndependentFlip: implausible location (delta 0x%llX) — leaving unpatched",
			(unsigned long long)absDelta);
		log_to_file(msg);
		return;
	}

	__try {
		int curVal = *dif;
		if (curVal != 0 && curVal != 1) {
			char msg[160];
			snprintf(msg, sizeof(msg),
				"DisableIndependentFlip: non-boolean value %d at delta 0x%llX — leaving unpatched",
				curVal, (unsigned long long)absDelta);
			log_to_file(msg);
			return;
		}
	}
	__except (EXCEPTION_EXECUTE_HANDLER) {
		log_to_file("DisableIndependentFlip: candidate not readable — leaving unpatched");
		return;
	}

	g_pDisableIndependentFlip = dif;
	{
		char msg[128];
		snprintf(msg, sizeof(msg),
			"DisableIndependentFlip resolved by name (delta 0x%llX from OverlayTestMode)",
			(unsigned long long)absDelta);
		log_to_file(msg);
	}
}

// --- Heartbeat event: signals to host that the DWM hook is active ---
static HANDLE g_heartbeatEvent = NULL;
// Capability: this DLL takes live FALD panel-file deliveries (dwm_hook_config.h DWM_HOOK_FALD_PANEL_LIVE_EVENT).
// Created and closed with the heartbeat: the host checks it before delivering instead of re-injecting.
static HANDLE g_faldPanelLiveEvent = NULL;
// Both events are closed from two places that can overlap (the host monitor thread on host exit, DLL_PROCESS_DETACH
// when that thread's 200 ms join times out): exactly one closer takes the handle.
static void CloseHandleOnce(HANDLE* h) {
	HANDLE taken = (HANDLE)InterlockedExchangePointer((PVOID volatile*)h, NULL);
	if (taken) CloseHandle(taken);
}

// --- Host process monitoring: detect orphaned injection ---
// dwm.exe (Window Manager\DWM-n) cannot open the host process, so the host holds a named mutex for as long as it
// lives and this DLL's monitor thread blocks on it: the kernel abandons the mutex the moment the host process ends
// (shared/dwm_hook_host_alive.h). No polling. Only when the host did not offer the mutex (an older host), or it
// cannot be opened or is not held at attach, the old check runs instead: the process list, read every 5 s
// (CreateToolhelp32Snapshot, several ms inside dwm.exe each time).
static DWORD g_hostPid = 0;
static bool g_hostAliveMutexOffered = false;   // host.pid said the host owns its liveness mutex
static HANDLE g_hostMonitorThread = NULL;
static HANDLE g_hostMonitorStopEvent = NULL;
static SRWLOCK g_revertLock = SRWLOCK_INIT;
static bool g_hookRevertedDone = false;        // protected by g_revertLock: ensures concurrent callers wait for completion
static std::atomic<bool> g_hooksInstalled{ false };

// --- Leaving dwm.exe (shared/dwm_hook_unload.h) ---
// The DLL is unmapped only after it has seen that no thread of dwm.exe is inside it. g_hookCalls counts the threads
// inside detours (DwmHookCallScope, every detour's first statement) and the DLL's own threads (the attach worker,
// monitor thread, unload thread) for as long as they live; the trampoline slots are remembered so the frozen look
// (DwmHookThreadsOutside) can also see a thread that sits on MinHook's relay jump.
static HMODULE g_hModule = NULL;
static DwmHookCallGate g_hookCalls;
static void* g_trampolines[32] = {};
static int g_numTrampolines = 0;
static bool g_trampolinesUntracked = false;       // more hooks than slots: never claim "nobody inside"
static std::atomic<bool> g_unloadPrepared{ false }; // the unload/attach-fail thread drained and tore down
// The unload thread: parked since attach on { its stop event, the host's request } (UnloadThreadFunc). The host never
// starts a thread in here: a thread whose start address is inside the DLL is inside it before anything can count it.
static HANDLE g_unloadThread = NULL;
static HANDLE g_unloadThreadStopEvent = NULL;     // manual-reset; set by DLL_PROCESS_DETACH of a plain FreeLibrary
static HANDLE g_unloadRequestEvent = NULL;        // named, auto-reset: the host asks (DWM_HOOK_UNLOAD_REQUEST_EVENT_FMT)
static HANDLE g_unloadBusyEvent = NULL;           // named, manual-reset: this DLL refused and stays loaded
static HANDLE g_attachWorkerThread = NULL;        // offloads heavy attach work outside LdrpLoaderLock
static HANDLE g_attachDoneEvent = NULL;           // named, manual-reset: signaled when attach worker finishes staging/hooks
static HANDLE g_attachOkEvent = NULL;             // named, manual-reset: signaled before g_attachDoneEvent iff attach succeeded

static MH_STATUS HookCreateTracked(LPVOID target, LPVOID detour, LPVOID* original)
{
	const MH_STATUS status = (MH_CreateHook)(target, detour, original);
	if (status == MH_OK && original && *original) {
		if (g_numTrampolines < (int)_countof(g_trampolines)) g_trampolines[g_numTrampolines++] = *original;
		else g_trampolinesUntracked = true;
	}
	return status;
}

// MinHook's trampoline pages freed: the remembered slots are no longer ours to look for.
static void HookUninitialize()
{
	(MH_Uninitialize)();
	g_numTrampolines = 0;
}

// --- The other direction: the hook cannot work, and the host must see it as gone ---
// A failed InitializeStuff is final for the injection (hook_render.cpp HookEnsureInitialized): nothing is corrected,
// while the heartbeat would go on telling the host that the hook works. The present path reports it ONCE, with a
// SetEvent and nothing else; the monitor thread (the same wait as the host's mutex) reverts the patches and hooks and
// closes the heartbeat. The host's watchdog then finds no hook and takes its bounded re-injection, then the overlay.
static HANDLE g_hookFailedEvent = NULL;        // manual-reset; set by NoteRenderInitFailed, waited on by the monitor thread
static DwmHookFailureLatch g_hookFailedLatch;

// --- Shared memory IPC: live parameter updates from host ---
static HANDLE g_sharedMemHandle = NULL;
static const DwmHookSharedConfig* g_sharedConfig = NULL;
static bool g_sharedHasTail = false;   // the view covers DwmHookSharedConfigEx (host is new enough)
static uint32_t g_localConfigVersion = 0;

// Local tonemap params per monitor (updated from shared memory)
static LocalTonemapParams g_localTonemap[MAX_DWM_HOOK_MONITORS] = {};
static int g_numLocalTonemap = 0;

// Forward declarations for shared memory functions
static void UpdateLocalTonemapFromShared();

static bool IsProcessAlive(DWORD pid)
{
	HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
	if (snap == INVALID_HANDLE_VALUE) return true;  // Can't check, assume alive

	PROCESSENTRY32W pe{};
	pe.dwSize = sizeof(pe);
	bool found = false;

	if (Process32FirstW(snap, &pe)) {
		do {
			if (pe.th32ProcessID == pid) {
				found = true;
				break;
			}
		} while (Process32NextW(snap, &pe));
	}

	CloseHandle(snap);
	return found;
}

// Every MinHook hook disabled: no thread can ENTER a detour any more. A thread that is already inside one stays there
// until it returns (MH_DisableHook only moves threads that sit in a trampoline or in the patched first bytes).
// False = MinHook could not do it (its thread freeze or a page protection failed) and a hook may still be live:
// nothing may be freed or unmapped on the strength of this call. Safe to call again (all off already = MH_OK).
static bool DisableHooksChecked()
{
	const MH_STATUS status = MH_DisableHook(MH_ALL_HOOKS);
	if (status == MH_OK || status == MH_ERROR_NOT_INITIALIZED) return true;   // (not initialised: no hook exists)
	char msg[96];
	sprintf_s(msg, "WARNING: MH_DisableHook failed (%d): a hook may still be live", (int)status);
	log_to_file(msg);
	return false;
}

// Atomically patch or restore the first 3 bytes of OverlaysEnabled while every other thread of dwm.exe is frozen
// and verified to have RIP outside [func, func + 17). Never writes 0xCC to bytes 3..16; preserves bytes 3..7 verbatim
// via InterlockedExchange64 when 8-byte aligned (or under the full thread freeze otherwise).
static bool PatchOverlaysEnabledSafely(unsigned char* func, const unsigned char newBytes[3], bool saveOrig)
{
	if (!func) return false;
	const DWORD pid = GetCurrentProcessId(), self = GetCurrentThreadId();
	const uintptr_t rangeBegin = (uintptr_t)func;
	const uintptr_t rangeEnd = rangeBegin + 17;

	for (int attempt = 0; attempt < 10; attempt++) {
		DWORD tids[kDwmHookMaxFrozenThreads];
		HANDLE held[kDwmHookMaxFrozenThreads];
		int numTids = 0;

		HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
		if (snap == INVALID_HANDLE_VALUE) return false;
		THREADENTRY32 te{};
		te.dwSize = sizeof(te);
		BOOL more = Thread32First(snap, &te);
		DWORD enumErr = more ? ERROR_SUCCESS : GetLastError();
		bool tooMany = false;
		while (more) {
			if (te.th32OwnerProcessID == pid && te.th32ThreadID != self) {
				if (numTids == kDwmHookMaxFrozenThreads) { tooMany = true; break; }
				tids[numTids++] = te.th32ThreadID;
			}
			te.dwSize = sizeof(te);
			more = Thread32Next(snap, &te);
			if (!more) enumErr = GetLastError();
		}
		CloseHandle(snap);
		if (tooMany || enumErr != ERROR_NO_MORE_FILES) return false;

		int numHeld = 0;
		bool busy = false;
		bool unseen = false;
		for (int i = 0; i < numTids; i++) {
			HANDLE t = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_LIMITED_INFORMATION | SYNCHRONIZE,
			                      FALSE, tids[i]);
			if (!t) {
				if (GetLastError() != ERROR_INVALID_PARAMETER) unseen = true;
				continue;
			}
			if (GetProcessIdOfThread(t) != pid) { CloseHandle(t); continue; }
			if (SuspendThread(t) == (DWORD)-1) {
				if (WaitForSingleObject(t, 0) != WAIT_OBJECT_0) unseen = true;
				CloseHandle(t);
				continue;
			}
			held[numHeld++] = t;
			CONTEXT ctx{};
			ctx.ContextFlags = CONTEXT_CONTROL;
			if (!GetThreadContext(t, &ctx)) { unseen = true; continue; }
			const uintptr_t ip = (uintptr_t)ctx.Rip;
			if (ip >= rangeBegin && ip < rangeEnd) busy = true;
		}

		bool patched = false;
		if (!busy && !unseen) {
			DWORD oldProt = 0;
			if (VirtualProtect(func, 17, PAGE_EXECUTE_READWRITE, &oldProt)) {
				if (saveOrig) memcpy(g_overlaysEnabledOrigBytes, func, 17);
				if (((uintptr_t)func & 7u) == 0u) {
					LONG64 word = 0;
					memcpy(&word, func, sizeof(word));
					unsigned char* wb = (unsigned char*)&word;
					wb[0] = newBytes[0];
					wb[1] = newBytes[1];
					wb[2] = newBytes[2];
					InterlockedExchange64((volatile LONG64*)func, word);
				} else {
					func[0] = newBytes[0];
					func[1] = newBytes[1];
					func[2] = newBytes[2];
				}
				DWORD dummy = 0;
				VirtualProtect(func, 17, oldProt, &dummy);
				FlushInstructionCache(GetCurrentProcess(), func, 8);
				patched = true;
			}
		}

		for (int i = numHeld - 1; i >= 0; i--) {
			ResumeThread(held[i]);
			CloseHandle(held[i]);
		}
		if (patched) return true;
		if (!busy) return false;
		Sleep(2);
	}
	return false;
}

// DWM's globals and the OverlaysEnabled bytes back as they were, then the hooks off (DisableHooksChecked: whoever
// goes on to unload asks again and reads the answer). Serialized under g_revertLock so a concurrent caller
// (HostMonitorThreadFunc vs UnloadNow vs DLL_PROCESS_DETACH) waits until restoration finishes rather than racing ahead.
static void RestorePatchesAndDisableHooks()
{
	if (g_overlayTestModePatched && g_pOverlayTestMode != NULL) {
		__try { *g_pOverlayTestMode = g_savedOverlayTestMode; }
		__except (EXCEPTION_EXECUTE_HANDLER) {}
		g_overlayTestModePatched = false;
	}
	if (g_disableIndependentFlipPatched && g_pDisableIndependentFlip != NULL) {
		__try { *g_pDisableIndependentFlip = g_savedDisableIndependentFlip; }
		__except (EXCEPTION_EXECUTE_HANDLER) {}
		g_disableIndependentFlipPatched = false;
	}
	if (g_overlaysEnabledPatchAddr != NULL) {
		unsigned char* addr = g_overlaysEnabledPatchAddr;
		g_overlaysEnabledPatchAddr = NULL;
		if (!PatchOverlaysEnabledSafely(addr, g_overlaysEnabledOrigBytes, false)) {
			// Fallback if thread enumeration failed during detach: restore only the 3 patched bytes + flush.
			DWORD oldProt = 0;
			if (VirtualProtect(addr, 8, PAGE_EXECUTE_READWRITE, &oldProt)) {
				if (((uintptr_t)addr & 7u) == 0u) {
					LONG64 word = 0;
					memcpy(&word, addr, sizeof(word));
					memcpy(&word, g_overlaysEnabledOrigBytes, 3);
					InterlockedExchange64((volatile LONG64*)addr, word);
				} else {
					memcpy(addr, g_overlaysEnabledOrigBytes, 3);
				}
				DWORD dummy = 0;
				VirtualProtect(addr, 8, oldProt, &dummy);
				FlushInstructionCache(GetCurrentProcess(), addr, 8);
			}
		}
	}
	DisableHooksChecked();
}

static void EnsurePatchesRestoredAndHooksDisabled()
{
	AcquireSRWLockExclusive(&g_revertLock);
	if (!g_hookRevertedDone) {
		RestorePatchesAndDisableHooks();
		g_hookRevertedDone = true;
	}
	ReleaseSRWLockExclusive(&g_revertLock);
}

// Waits until no thread of dwm.exe is inside this DLL (shared/dwm_hook_unload.h): the count of threads inside reads 0
// and, with every other thread suspended, no instruction pointer is in the image or in a trampoline slot.
// Only after the hooks are disabled. False = the budget ran out: the caller must not free what a detour uses.
// `why` (may be NULL): what the last frozen look found, for the log line of a refusal.
struct HookDrainOps {
	DwmHookCodeRange ranges[1 + _countof(g_trampolines)];
	int numRanges = 0;
	bool usable = false;
	int looks = 0;
	int lastResult = -1;
	DwmHookLook last;
	long Inside() { return g_hookCalls.inside.load(std::memory_order_acquire); }
	int ThreadsOutside()
	{
		if (!usable) return -1;
		looks++;
		lastResult = DwmHookThreadsOutside(ranges, numRanges, &g_hookCalls, &last);
		return lastResult;
	}
	unsigned long long NowMs() { return GetTickCount64(); }
	void Pause(unsigned ms) { Sleep(ms); }
};

static bool DrainHookThreads(unsigned budgetMs, char* why = NULL, size_t whyBytes = 0)
{
	HookDrainOps ops;
	if (g_hModule != NULL && !g_trampolinesUntracked) {
		const BYTE* base = (const BYTE*)g_hModule;
		const IMAGE_DOS_HEADER* dos = (const IMAGE_DOS_HEADER*)base;
		const IMAGE_NT_HEADERS* nt = (const IMAGE_NT_HEADERS*)(base + dos->e_lfanew);
		ops.ranges[ops.numRanges++] = { (uintptr_t)base, (uintptr_t)base + nt->OptionalHeader.SizeOfImage };
		// A trampoline and its relay jump share one MinHook slot (minhook/src/buffer.h MEMORY_SLOT_SIZE, 64 on x64).
		for (int i = 0; i < g_numTrampolines; i++)
			ops.ranges[ops.numRanges++] = { (uintptr_t)g_trampolines[i], (uintptr_t)g_trampolines[i] + 64 };
		ops.usable = true;
	}
	const bool clear = DwmHookDrainHooks(ops, budgetMs);
	if (!clear && why != NULL && whyBytes > 0) {
		// Which of the three it was: a thread counted inside, a thread standing in our code, or a thread the look
		// could not read (that one is never taken as "outside").
		if (!ops.usable)
			sprintf_s(why, whyBytes, "the hook's code ranges are not known (%d trampolines untracked)", g_numTrampolines);
		else if (ops.looks == 0)
			sprintf_s(why, whyBytes, "%ld thread(s) counted inside for the whole wait", ops.Inside());
		else if (ops.lastResult == 0 && ops.last.insideTid != 0)
			sprintf_s(why, whyBytes, "thread %lu stands at %p inside the hook's code (count %ld, %d looks)",
				ops.last.insideTid, (void*)ops.last.insideIp, ops.last.count, ops.looks);
		else if (ops.lastResult == 0)
			sprintf_s(why, whyBytes, "%ld thread(s) counted inside at the last of %d looks", ops.last.count, ops.looks);
		else
			sprintf_s(why, whyBytes, "a thread could not be looked at (reason %d, thread %lu, error %lu, %d threads seen, %d looks)",
				(int)ops.last.unseen, ops.last.unseenTid, ops.last.unseenError, ops.last.threads, ops.looks);
	}
	return clear;
}

// Everything a detour could touch, freed. Only after DrainHookThreads returned true (or, in DLL_PROCESS_DETACH of a
// plain FreeLibrary, when the image is about to be unmapped whatever this does).
// `closeUnloadEvents`: false on the unload-thread path so g_unloadRequestEvent stays open until after
// UninitializeStuff() and g_unloadPrepared = true, right before FreeLibraryAndExitThread.
static void TeardownAfterDrain(bool closeUnloadEvents)
{
	// MinHook's trampoline pages too (also when the monitor thread did the revert: it only disables, and a hook that
	// cannot render is unloaded by a live host on every re-injection).
	HookUninitialize();
	if (g_attachWorkerThread) { CloseHandle(g_attachWorkerThread); g_attachWorkerThread = NULL; }
	if (closeUnloadEvents) {
		CloseHandleOnce(&g_attachDoneEvent);
		CloseHandleOnce(&g_attachOkEvent);
	}
	if (g_hostMonitorThread) { CloseHandle(g_hostMonitorThread); g_hostMonitorThread = NULL; }
	if (g_hostMonitorStopEvent) { CloseHandle(g_hostMonitorStopEvent); g_hostMonitorStopEvent = NULL; }
	if (g_unloadThread) { CloseHandle(g_unloadThread); g_unloadThread = NULL; }
	if (g_unloadThreadStopEvent) { CloseHandle(g_unloadThreadStopEvent); g_unloadThreadStopEvent = NULL; }
	CloseHandleOnce(&g_hookFailedEvent);
	if (g_sharedConfig) { UnmapViewOfFile((void*)g_sharedConfig); g_sharedConfig = NULL; }
	if (g_sharedMemHandle) { CloseHandle(g_sharedMemHandle); g_sharedMemHandle = NULL; }
	ReleaseMhcPreviewMapping();
	UninitializeStuff();
	if (closeUnloadEvents) {
		CloseHandleOnce(&g_unloadRequestEvent);
		CloseHandleOnce(&g_unloadBusyEvent);
	}
}

// The host is gone, or this hook cannot render: put DWM back as it was and close the heartbeat. The DLL stays loaded,
// inert (the next injection unloads it first). Monitor thread only: MH_DisableHook suspends dwm.exe's threads while it
// patches, never something for the present path.
static void RevertHook(bool hostGone)
{
	log_to_file(hostGone ? "Host process exited unexpectedly, reverting DWM hook..."
	                     : "The hook's rendering resources could not be created, reverting DWM hook (the host re-injects)...");

	EnsurePatchesRestoredAndHooksDisabled();

	// Close heartbeat event so the host's watchdog (this host, or a restarted one) sees the hook as gone; with it the
	// live panel-delivery capability. Nothing else tells a host that a hook works.
	CloseHandleOnce(&g_heartbeatEvent);
	CloseHandleOnce(&g_faldPanelLiveEvent);

	log_to_file(hostGone ? "DWM hook reverted (host exit) — DLL remains loaded but inert"
	                     : "DWM hook reverted (render init failed) — DLL remains loaded but inert");
}

// Present path, after the apply call: the one report that this hook cannot render. A bool read per present; on the
// one present that finds the failure, a SetEvent (the monitor thread does the rest). Without a monitor thread the
// heartbeat is closed right here (a CloseHandle, once): the host still sees the hook as gone, the patches stay until
// its re-injection unloads this DLL.
static inline void NoteRenderInitFailed()
{
	if (!g_hookFailedLatch.Report(HookRenderInitFailed())) return;
	// (the event exists before the hooks are enabled, and only while a monitor thread is there, or about to be, to serve it)
	HANDLE failed = g_hookFailedEvent;
	if (failed != NULL) {
		SetEvent(failed);
	} else {
		CloseHandleOnce(&g_heartbeatEvent);
		CloseHandleOnce(&g_faldPanelLiveEvent);
	}
}

// The host's liveness mutex, opened and probed once: non-NULL only when another thread (the host) owns it right now.
static HANDLE OpenHeldHostMutex()
{
	if (!g_hostAliveMutexOffered) {
		log_to_file("Host monitor: the host offers no liveness mutex (older host) — polling the process list");
		return NULL;
	}
	wchar_t name[96];
	DwmHookHostAliveMutexName(g_hostPid, name, _countof(name));
	// MUTEX_MODIFY_STATE: a wait that hands the mutex to this thread is followed by ReleaseMutex.
	HANDLE m = OpenMutexW(SYNCHRONIZE | MUTEX_MODIFY_STATE, FALSE, name);
	if (!m) {
		char msg[128];
		sprintf_s(msg, "Host monitor: liveness mutex not opened (error %lu) — polling the process list", GetLastError());
		log_to_file(msg);
		return NULL;
	}
	switch (DwmHookClassifyHostProbe(WaitForSingleObject(m, 0))) {
	case DwmHookHostProbe::Held:
		return m;
	case DwmHookHostProbe::NotHeld:
		ReleaseMutex(m);   // the probe took it: nobody held it
		log_to_file("Host monitor: liveness mutex exists but is not held — polling the process list");
		break;
	default:
		log_to_file("Host monitor: liveness mutex cannot be waited on — polling the process list");
		break;
	}
	CloseHandle(m);
	return NULL;
}

// One thread, one wait, both directions (shared/dwm_hook_host_alive.h): { stop, hook failed, the host's mutex }.
// With the mutex held by the host there is no timeout: no wake-up at all while the host lives and the hook works.
// Without it (an older host, or the mutex could not be used) the wait times out every 5 s to read the process list;
// without even a host pid only stop and hook-failed are served.
static DWORD HostMonitorThreadBody();

// The monitor thread is a thread inside this DLL like any thread in a detour: it is counted in g_hookCalls from
// before its CreateThread until this last statement, so an unload waits for it (shared/dwm_hook_unload.h). A join on
// its handle cannot do that under the loader lock: a thread that returns still needs that lock to end.
static DWORD WINAPI HostMonitorThreadFunc(LPVOID)
{
	const DWORD result = HostMonitorThreadBody();
	g_hookCalls.inside.fetch_sub(1, std::memory_order_acq_rel);
	return result;
}

static DWORD HostMonitorThreadBody()
{
	HANDLE hostMutex = (g_hostPid != 0) ? OpenHeldHostMutex() : NULL;
	bool pollingHost = (g_hostPid != 0) && hostMutex == NULL;
	if (hostMutex) log_to_file("Host monitor: waiting on the host's liveness mutex (no polling)");

	for (;;) {
		HANDLE waits[3] = { g_hostMonitorStopEvent, g_hookFailedEvent, hostMutex };
		bool owns = false;
		const DwmHookMonitorWake wake = DwmHookClassifyMonitorWait(
			WaitForMultipleObjects(hostMutex ? 3 : 2, waits, FALSE, DwmHookMonitorTimeoutMs(pollingHost)),
			hostMutex != NULL, &owns);
		if (owns) ReleaseMutex(hostMutex);
		const DwmHookMonitorAction action = DwmHookMonitorDecide(wake, hostMutex != NULL, pollingHost);
		if (action == DwmHookMonitorAction::WaitAgain) continue;
		if (action == DwmHookMonitorAction::PollHost) {
			if (IsProcessAlive(g_hostPid)) continue;
			RevertHook(true);
			return 0;
		}
		if (action == DwmHookMonitorAction::Backoff) {
			// The wait itself failed (never seen): no spinning. The stop event alone for one interval, then the checks by hand.
			if (WaitForSingleObject(g_hostMonitorStopEvent, kDwmHookHostPollMs) == WAIT_OBJECT_0) return 0;
			if (HookRenderInitFailed()) { RevertHook(false); return 0; }
			if (pollingHost && !IsProcessAlive(g_hostPid)) { RevertHook(true); return 0; }
			continue;
		}
		if (hostMutex) { CloseHandle(hostMutex); hostMutex = NULL; }
		switch (action) {
		case DwmHookMonitorAction::RevertHostGone:   RevertHook(true); return 0;
		case DwmHookMonitorAction::RevertHookFailed: RevertHook(false); return 0;
		case DwmHookMonitorAction::DropMutexAndPoll:
			log_to_file("Host monitor: the wait on the liveness mutex failed — polling the process list");
			pollingHost = true;
			continue;
		default: return 0;   // Exit: normal shutdown (the DLL is unloading); nothing more on this path
		}
	}
}

// A Global\ event this DLL announces something with (the heartbeat, the live-delivery capability), with `sa`'s
// descriptor. An event of that name that already existed is used only when SYSTEM, Administrators or a Window
// Manager account made it (another session's dwm.exe, an older DLL of ours); one anybody else made is closed (NULL).
// No allocation (DllMain): the owner is read into a stack buffer.
static HANDLE DwmHookOwnedEvent(SECURITY_ATTRIBUTES* sa, const wchar_t* name)
{
	HANDLE h = CreateEventW(sa, TRUE, TRUE, name);
	if (h && GetLastError() == ERROR_ALREADY_EXISTS && !DwmHookHandleOwnerTrusted(h)) {
		log_to_file("WARNING: a named event of ours was created by another account - not used");
		CloseHandle(h);
		h = NULL;
	}
	return h;
}

// Read the host PID (and whether the host owns its liveness mutex) from the staging file written by the injector.
// Stack only: DllMain calls this under the loader lock.
static DWORD ReadHostPid(bool* aliveMutex)
{
	if (aliveMutex) *aliveMutex = false;
	char pidPath[MAX_PATH] = {0};
	if (!DwmHookStagePathA(DWM_HOOK_HOST_PID_FILE_A, pidPath, sizeof(pidPath))) return 0;

	FILE* pf = NULL;
	if (fopen_s(&pf, pidPath, "r") != 0 || !pf) return 0;

	char text[96] = {0};
	const size_t n = fread(text, 1, sizeof(text) - 1, pf);
	fclose(pf);
	text[n] = '\0';

	unsigned long pid = 0;
	if (!DwmHookParseHostPidFile(text, &pid, aliveMutex)) return 0;
	return (DWORD)pid;
}

bool aob_match_inverse(const void* buf1, const void* mask, const int buf_len)
{
	return dwm_scan::AobMismatch((const unsigned char*)buf1, (const unsigned char*)mask,
	                             buf_len > 0 ? (size_t)buf_len : 0u);
}

// The 24H2-build path choice (DllMain, OS build 26100..26199 only): does this dwmcore carry the 25H2 code? Both 25H2
// anchors must resolve: COverlayContext::Present, and COverlayContext::OverlaysEnabled with its OverlayTestMode
// operand (rip+7+disp32) inside the image. Stack only (loader lock). A COPY of Dwmcore25h2AnchorsResolve in
// src/dwmcore_scan.cpp (the host mirrors this choice for its pre-flight and notice): keep the two in step.
static bool Dwmcore25h2AnchorsResolve(const unsigned char* base, size_t size)
{
	bool present = false, overlays = false;
	for (size_t i = 0; i < size && !(present && overlays); i++)
	{
		const unsigned char* a = base + i;
		const size_t left = size - i;
		if (!present && sizeof COverlayContext_Present_bytes_w11_25h2 <= left &&
			!aob_match_inverse(a, COverlayContext_Present_bytes_w11_25h2, sizeof COverlayContext_Present_bytes_w11_25h2))
			present = true;
		if (!overlays && sizeof COverlayContext_OverlaysEnabled_bytes_w11_25h2 <= left &&
			!aob_match_inverse(a, COverlayContext_OverlaysEnabled_bytes_w11_25h2, sizeof COverlayContext_OverlaysEnabled_bytes_w11_25h2))
		{
			const long long otm = (long long)i + 7 + *(const int*)(a + 2);
			if (otm >= 0 && (unsigned long long)otm < size) overlays = true;
		}
	}
	return present && overlays;
}


// Suspicious-change debounce: require N consecutive identical observations of a
// monitor-set shrink or HDR-flag flip before accepting, to ride out transient DXGI
// hiccups (e.g., fullscreen video temporarily hiding a monitor, or HDR mid-transition
// misreporting a monitor's color space). Benign changes (topology growth, tonemap
// param tweaks) apply immediately.
static int g_suspiciousChangeCount = 0;
#define SUSPICIOUS_CHANGE_DEBOUNCE 3

static void UpdateLocalTonemapFromShared() {
	if (!g_sharedConfig) return;

	const volatile uint32_t* verPtr = reinterpret_cast<const volatile uint32_t*>(&g_sharedConfig->version);
	uint32_t v1 = *verPtr;
	if (v1 == g_localConfigVersion) return;
	if (v1 & 1) return;  // Odd version = writer in progress

	std::atomic_thread_fence(std::memory_order_acquire);

	// Head and tail are copied inside the same seqlock window (the host writes both in one pass).
	DwmHookSharedConfigEx localEx;          // 1.5 KB on the stack; not static (callers may race)
	memset(&localEx, 0, sizeof(localEx));
	memcpy(&localEx, (const void*)g_sharedConfig,
	       g_sharedHasTail ? sizeof(DwmHookSharedConfigEx) : sizeof(DwmHookSharedConfig));
	DwmHookSharedConfig& local = localEx.head;

	std::atomic_thread_fence(std::memory_order_acq_rel);
	uint32_t v2 = *verPtr;
	if (v1 != v2) return;
	const bool tailValid = g_sharedHasTail && localEx.tail.magic == DWM_HOOK_TAIL_MAGIC &&
	                       localEx.tail.layoutVersion == DWM_HOOK_TAIL_LAYOUT_VERSION &&
	                       localEx.tail.tuningBytes == sizeof(DwmHookFaldTuning);

	// A host-triggered FALD dump is only RECORDED under the lock below; it is armed by this object's destructor, which runs
	// after unlockState's (declared after it), on every return path: nothing of the dump (its lock, any I/O, a log line)
	// ever happens while g_hookStateLock is held exclusively.
	struct DeferredFaldDumpArm {
		bool armed = false;
		int left = 0, top = 0;
		~DeferredFaldDumpArm() { if (armed) FaldArmHookDump(left, top); }
	} deferredDump;
	AcquireSRWLockExclusive(&g_hookStateLock);
	struct UnlockHookState { ~UnlockHookState() { ReleaseSRWLockExclusive(&g_hookStateLock); } } unlockState;
	if (v1 == g_localConfigVersion) return;
	g_localConfigVersion = local.version;

	// Clamp numMonitors to prevent OOB from shared memory
	uint32_t numMons = (local.numMonitors < MAX_DWM_HOOK_MONITORS) ? local.numMonitors : MAX_DWM_HOOK_MONITORS;

	// Identity beacon session state — applied immediately, never debounced (a session is a
	// short host-driven burst; the colour table is only meaningful while it is active).
	if (local.beaconActive && !g_beaconActive) {
		char bmsg[96];
		snprintf(bmsg, sizeof(bmsg), "beacon: session %u active (size %u)", local.beaconGeneration, local.beaconSize);
		log_to_file(bmsg);
	}
	g_beaconActive = local.beaconActive;
	g_hdrDitherOff = local.hdrDitherOff ? 1u : 0u;
	g_mhcPreviewWantGen.store(local.mhcPreviewGen, std::memory_order_release);   // live edit preview: picked up by RenderLUT (MhcPreviewSync)
	g_mhcStandingWantGen.store(local.mhcStandingGen, std::memory_order_release); // standing MHC stages: picked up by RenderLUT (MhcStandingSync)
	// The HDR output dither is sized for a 10-bit PQ link (shared/hdr_dither.h): note any HDR monitor below that once.
	static uint32_t s_loggedLowBpcMask = 0;
	for (uint32_t i = 0; i < numMons && i < 32; i++) {
		const DwmHookMonitorConfig& m = local.monitors[i];
		if (m.isHdr && m.bpc > 0 && m.bpc < 10) {
			if (!(s_loggedLowBpcMask & (1u << i))) {
				s_loggedLowBpcMask |= (1u << i);
				char dmsg[128];
				snprintf(dmsg, sizeof(dmsg), "hdr dither: monitor at (%d,%d) is HDR on a %u-bpc link; "
					"the dither is sized for 10-bit (driver dithering expected)", m.left, m.top, m.bpc);
				log_to_file(dmsg);
			}
		} else {
			s_loggedLowBpcMask &= ~(1u << i);
		}
	}
	g_beaconGeneration = local.beaconGeneration;
	g_beaconSize = local.beaconSize;
	g_numBeaconColors = 0;
	for (uint32_t i = 0; i < numMons && g_numBeaconColors < 16; i++) {
		g_beaconColors[g_numBeaconColors].left = local.monitors[i].left;
		g_beaconColors[g_numBeaconColors].top = local.monitors[i].top;
		g_beaconColors[g_numBeaconColors].colorId = local.monitors[i].beaconColorId;
		g_numBeaconColors++;
	}

	// Classify this update as suspicious if:
	//  (a) monitor count shrank, or
	//  (b) a monitor at a position present in both old and new state flipped HDR flag.
	// Suspicious updates are held for SUSPICIOUS_CHANGE_DEBOUNCE consecutive updates
	// before the new monitor state is applied. Tonemap params still update immediately.
	bool suspicious = false;
	if (g_numMonitorHdrStates > 0) {
		if ((int)numMons < g_numMonitorHdrStates) {
			suspicious = true;
		} else {
			for (uint32_t i = 0; i < numMons; i++) {
				for (int j = 0; j < g_numMonitorHdrStates; j++) {
					if ((int)local.monitors[i].left == g_monitorHdrStates[j].left &&
					    (int)local.monitors[i].top == g_monitorHdrStates[j].top) {
						bool newHdr = (local.monitors[i].isHdr != 0);
						if (newHdr != g_monitorHdrStates[j].isHdr) { suspicious = true; }
						break;
					}
				}
				if (suspicious) break;
			}
		}
	}

	bool applyMonitorState = true;
	if (suspicious) {
		g_suspiciousChangeCount++;
		if (g_suspiciousChangeCount < SUSPICIOUS_CHANGE_DEBOUNCE) {
			applyMonitorState = false;
		}
		if (g_suspiciousChangeCount == 1) {
			char msg[160];
			snprintf(msg, sizeof(msg),
				"Monitor state change looks suspicious (count %d->%u) — debouncing",
				g_numMonitorHdrStates, numMons);
			log_to_file(msg);
		} else if (g_suspiciousChangeCount == SUSPICIOUS_CHANGE_DEBOUNCE) {
			log_to_file("Monitor state change persisted — accepting after debounce");
			g_suspiciousChangeCount = 0;
		}
	} else {
		if (g_suspiciousChangeCount > 0) {
			log_to_file("Monitor state change canceled (state recovered)");
		}
		g_suspiciousChangeCount = 0;
	}

	// Update monitor HDR states from shared memory (gated on debounce result).
	// Also invalidate context position cache if topology actually changed, so stale
	// ctx→monitor mappings don't route rendering to the wrong pipeline.
	if (applyMonitorState) {
		bool topologyChanged = ((int)numMons != g_numMonitorHdrStates);
		if (!topologyChanged) {
			for (uint32_t i = 0; i < numMons; i++) {
				if ((int)local.monitors[i].left != g_monitorHdrStates[i].left ||
				    (int)local.monitors[i].top != g_monitorHdrStates[i].top) {
					topologyChanged = true; break;
				}
			}
		}

		g_numMonitorHdrStates = 0;
		for (uint32_t i = 0; i < numMons && g_numMonitorHdrStates < 16; i++) {
			auto& mc = local.monitors[i];
			auto& ms = g_monitorHdrStates[g_numMonitorHdrStates];
			ms.left = mc.left;
			ms.top = mc.top;
			ms.width = mc.width;
			ms.height = mc.height;
			ms.bpc = mc.bpc;
			ms.isHdr = (mc.isHdr != 0);
			g_numMonitorHdrStates++;
		}

		if (topologyChanged) {
			// Every context re-resolves on its next present (the cache is the only "seen" list).
			ResetContextRouting();
			// Pins were validated against the attach-time topology; a different one makes them
			// meaningless (and the routing file's mon lines will no longer match).
			g_routingPinsValid = false;
			g_numRoutingPins = 0;
			g_routingConfirmed = false;
		}
	}

	// Update local tonemap params — tied to monitor state so we also gate on debounce,
	// otherwise a shrunken-but-held monitor would lose its tonemap entry mid-Present.
	if (applyMonitorState) {
		g_numLocalTonemap = 0;
		for (uint32_t i = 0; i < numMons && g_numLocalTonemap < MAX_DWM_HOOK_MONITORS; i++) {
			auto& mc = local.monitors[i];
			auto& tp = g_localTonemap[g_numLocalTonemap];
			bool prevDynamic = tp.dynamicPeak;
			tp.left = mc.left;
			tp.top = mc.top;
			tp.enabled = (mc.tonemapEnabled != 0);
			tp.curve = mc.tonemapCurve;
			float srcPeak = mc.sourcePeakNits;
			float tgtPeak = mc.targetPeakNits;
			if (!std::isfinite(srcPeak)) srcPeak = 1000.0f;
			if (!std::isfinite(tgtPeak)) tgtPeak = 400.0f;
			if (srcPeak < 1.0f) srcPeak = 1.0f; else if (srcPeak > 10000.0f) srcPeak = 10000.0f;
			if (tgtPeak < 1.0f) tgtPeak = 1.0f; else if (tgtPeak > 10000.0f) tgtPeak = 10000.0f;
			tp.sourcePeakNits = srcPeak;
			tp.targetPeakNits = tgtPeak;
			tp.dynamicPeak = (mc.dynamicPeak != 0);
			tp.lutOff = ((local.lutOffMask >> i) & 1u) != 0;
			tp.pqSourcePeak = LinearToPQ(srcPeak / 10000.0f);
			tp.pqTargetPeak = LinearToPQ(tgtPeak / 10000.0f);
			if (tp.dynamicPeak != prevDynamic) {
				char msg[128];
				snprintf(msg, sizeof(msg), "Tonemap update: mon(%d,%d) dynamic=%d src=%.0f tgt=%.0f pqSrc=%.4f pqTgt=%.4f",
					tp.left, tp.top, tp.dynamicPeak ? 1 : 0,
					tp.sourcePeakNits, tp.targetPeakNits, tp.pqSourcePeak, tp.pqTargetPeak);
				log_to_file(msg);
			}
			g_numLocalTonemap++;
		}
		// FALD live settings ride the same pass: same key, same debounce, one word per monitor.
		g_numLocalFald = 0;
		for (uint32_t i = 0; i < numMons && g_numLocalFald < MAX_DWM_HOOK_MONITORS; i++) {
			auto& fp = g_localFald[g_numLocalFald];
			fp.left = local.monitors[i].left;
			fp.top = local.monitors[i].top;
			fp.flags = local.faldFlags[i];
			fp.hasTuning = tailValid;
			if (tailValid) fp.tuning = localEx.tail.fald[i];
			fp.hostPid = local.hostPid;   // live panel-file deliveries are named by it (hook_fald.h)
			g_numLocalFald++;
		}
		// Authenticated host-triggered FALD dump (shared/dwm_hook_config.h faldDumpRequest).
		static uint32_t s_lastFaldDumpGen = 0;
		const uint32_t dumpGen = local.faldDumpRequest >> 8;
		const uint32_t dumpIdx = local.faldDumpRequest & 0xFu;
		if (dumpGen != 0 && dumpGen != s_lastFaldDumpGen) {
			s_lastFaldDumpGen = dumpGen;
			if (dumpIdx < numMons) {
				deferredDump.armed = true;   // armed after the lock is released (DeferredFaldDumpArm above)
				deferredDump.left = local.monitors[dumpIdx].left;
				deferredDump.top = local.monitors[dumpIdx].top;
			}
		}
	}

	if (local.lutReloadFlag) {
		log_to_file("Shared memory: lutReloadFlag set (not yet implemented)");
	}
}

LocalTonemapParams* FindTonemapForMonitor(int left, int top) {
	for (int i = 0; i < g_numLocalTonemap; i++) {
		if (g_localTonemap[i].left == left && g_localTonemap[i].top == top)
			return &g_localTonemap[i];
	}
	return NULL;
}

LocalFaldParams g_localFald[MAX_DWM_HOOK_MONITORS] = {};
int g_numLocalFald = 0;

LocalFaldParams* FindFaldForMonitor(int left, int top) {
	for (int i = 0; i < g_numLocalFald; i++) {
		if (g_localFald[i].left == left && g_localFald[i].top == top)
			return &g_localFald[i];
	}
	return NULL;
}


typedef struct rectVec
{
	struct tagRECT* start;
	struct tagRECT* end;
	struct tagRECT* cap;
} rectVec;

typedef long (COverlayContext_Present_t)(void*, void*, unsigned int, rectVec*, unsigned int, bool);
typedef long long (COverlayContext_Present_24h2_t)(void*, void*, unsigned int, rectVec*, int, void*, bool);



COverlayContext_Present_t* COverlayContext_Present_orig = NULL;
COverlayContext_Present_t* COverlayContext_Present_real_orig = NULL;

COverlayContext_Present_24h2_t* COverlayContext_Present_orig_24h2 = NULL;
COverlayContext_Present_24h2_t* COverlayContext_Present_real_orig_24h2 = NULL;

// SEH-protected overlay swapchain info extraction.
// Reads hwProtected flag and IDXGISwapChain pointer from DWM internal structs via hardcoded offsets.
// Returns false on SEH exception (offset mismatch after Windows update) — caller should skip LUT.
static bool ReadOverlaySwapChainInfo(void* overlaySwapChain, bool& hwProtected, IDXGISwapChain*& swapChain)
{
	__try
	{
		hwProtected = false;
		swapChain = NULL;

		if (isWindows11_24h2)
			hwProtected = *((bool*)overlaySwapChain + IOverlaySwapChain_HardwareProtected_offset_w11_24h2);
		else if (isWindows11)
			hwProtected = *((bool*)overlaySwapChain + IOverlaySwapChain_HardwareProtected_offset_w11);
		else
			hwProtected = *((bool*)overlaySwapChain + IOverlaySwapChain_HardwareProtected_offset);

		if (!hwProtected) {
			if (isWindows11_24h2) {
				swapChain = *(IDXGISwapChain**)((unsigned char*)overlaySwapChain +
					IOverlaySwapChain_IDXGISwapChain_offset_w11_24h2);
			} else if (isWindows11) {
				int sub = *(int*)((unsigned char*)overlaySwapChain - 4);
				void* real = (unsigned char*)overlaySwapChain - sub - 0x1b0;
				swapChain = *(IDXGISwapChain**)((unsigned char*)real +
					IOverlaySwapChain_IDXGISwapChain_offset_w11);
			} else {
				swapChain = *(IDXGISwapChain**)((unsigned char*)overlaySwapChain +
					IOverlaySwapChain_IDXGISwapChain_offset);
			}
		}
		return true;
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		LOG_ONLY_ONCE("SEH exception reading overlay swapchain — skipping LUT application");
		hwProtected = false;
		swapChain = NULL;
		return false;
	}
}

// The 24H2 present hook's one-time diagnostic line. Out of line and stack only: the hook itself carries none of it.
static __declspec(noinline) void LogOverlaySwapChainInfoOnce(void* overlaySwapChain)
{
	char msg[192];
#ifdef _DEBUG
	snprintf(msg, sizeof(msg),
		"OverlaySwapChain address: 0x%p -- windows 11 25h2: %d -- windows 11 24h2: %d -- windows 11: %d",
		overlaySwapChain, isWindows11_25h2 ? 1 : 0, isWindows11_24h2 ? 1 : 0, isWindows11 ? 1 : 0);
#else
	(void)overlaySwapChain;
	snprintf(msg, sizeof(msg),
		"OverlaySwapChain active -- windows 11 25h2: %d -- windows 11 24h2: %d -- windows 11: %d",
		isWindows11_25h2 ? 1 : 0, isWindows11_24h2 ? 1 : 0, isWindows11 ? 1 : 0);
#endif
	log_to_file(msg);
}

// MinHook executes dynamically allocated RWX trampolines; bypass CFG solely for the indirect
// jump into those trampolines while keeping full Control Flow Guard on all other indirect calls.
template <typename Fn, typename... Args>
__declspec(noinline) __declspec(guard(nocf))
static auto CallMinHookTrampoline(Fn fn, Args... args) -> decltype(fn(args...))
{
	return fn(args...);
}

// SEH-guarded rectVec reader (no C++ destructors): validates pointers and caps numRects <= 4096.
static bool ReadRectVec(const rectVec* rv, struct tagRECT*& startOut, int& countOut)
{
	startOut = NULL;
	countOut = 0;
	__try
	{
		if (!rv || !rv->start || !rv->end || rv->end < rv->start) return false;
		const ptrdiff_t diff = rv->end - rv->start;
		if (diff < 0 || diff > 4096) return false;
		startOut = rv->start;
		countOut = (int)diff;
		return true;
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		LOG_ONLY_ONCE("SEH exception reading rectVec — skipping LUT application");
		return false;
	}
}

long long COverlayContext_Present_hook_24h2(void* self, void* overlaySwapChain, unsigned int a3, rectVec* rectVec,
	int a5, void* a6, bool a7)
{
	DwmHookCallScope inHook(g_hookCalls);   // first statement to return: shared/dwm_hook_unload.h
	if (g_diagNoLutDraw) {
		MarkContextCopiesStale(self);
		return CallMinHookTrampoline(COverlayContext_Present_orig_24h2, self, overlaySwapChain, a3, rectVec, a5, a6, a7);
	}

	// Check for shared memory updates (live tonemap param changes from host)
	UpdateLocalTonemapFromShared();

	{
		LOG_ONLY_ONCE("I am inside COverlayContext::Present hook inside the main if condition")
		// Built inside its once-guard: this is DWM's present path. (It used to build a std::stringstream, with its
		// heap allocations and locale, on every present of every monitor, to log one line once.)
		static bool swapchainInfoLogged = false;
		if (!swapchainInfoLogged) {
			swapchainInfoLogged = true;
			LogOverlaySwapChainInfoOnce(overlaySwapChain);
		}

		struct tagRECT* rects = NULL;
		int numRects = 0;
		if (!ReadRectVec(rectVec, rects, numRects)) {
			MarkContextCopiesStale(self);
			return CallMinHookTrampoline(COverlayContext_Present_orig_24h2, self, overlaySwapChain, a3, rectVec, a5, a6, a7);
		}

		if (isWindows11_25h2)
		{
			bool success = false;

			ID3D11Texture2D* backBuffer = GetBackBuffer_25H2(overlaySwapChain);
			if (backBuffer)
			{
				if (ApplyLUTDirect(self, backBuffer, rects, numRects))
				{
					SetLUTActive(self);
					success = true;
				}
				backBuffer->Release();
			}
			else
			{
				MarkContextCopiesStale(self);   // this present never reached the clean copies
			}

			// No fallback probing — ApplyLUTDirect returning false means
			// this monitor has no LUT configured, not a failure to try harder.

			if (!success)
			{
				UnsetLUTActive(self);
			}
		}
		else
		{
			bool hwProtected = false;
			IDXGISwapChain* swapChain = NULL;

			if (!ReadOverlaySwapChainInfo(overlaySwapChain, hwProtected, swapChain))
			{
				MarkContextCopiesStale(self);
				UnsetLUTActive(self);
			}
			else if (hwProtected)
			{
				MarkContextCopiesStale(self);
				LOG_ONLY_ONCE("Hardware protected - unsetting LUT active")
				UnsetLUTActive(self);
			}
			else if (swapChain != NULL && ApplyLUT(self, swapChain, rects, numRects))
			{
				LOG_ONLY_ONCE("Setting LUTactive")
				SetLUTActive(self);
			}
			else
			{
				LOG_ONLY_ONCE("Un-setting LUTactive")
				UnsetLUTActive(self);
			}
		}
	}

	NoteRenderInitFailed();   // a hook that cannot render tells the host, once (a bool read otherwise)
	return CallMinHookTrampoline(COverlayContext_Present_orig_24h2, self, overlaySwapChain, a3, rectVec, a5, a6, a7);
}


long COverlayContext_Present_hook(void* self, void* overlaySwapChain, unsigned int a3, rectVec* rectVec,
                                  unsigned int a5, bool a6)
{
	DwmHookCallScope inHook(g_hookCalls);   // first statement to return: shared/dwm_hook_unload.h
	UpdateLocalTonemapFromShared();

	if (_ReturnAddress() < (void*)COverlayContext_Present_real_orig)
	{
		LOG_ONLY_ONCE("I am inside COverlayContext::Present hook inside the main if condition")

		struct tagRECT* rects = NULL;
		int numRects = 0;
		if (!ReadRectVec(rectVec, rects, numRects)) {
			MarkContextCopiesStale(self);
			return CallMinHookTrampoline(COverlayContext_Present_orig, self, overlaySwapChain, a3, rectVec, a5, a6);
		}

		bool hwProtected = false;
		IDXGISwapChain* swapChain = NULL;

		if (!ReadOverlaySwapChainInfo(overlaySwapChain, hwProtected, swapChain))
		{
			MarkContextCopiesStale(self);
			UnsetLUTActive(self);
		}
		else if (hwProtected)
		{
			MarkContextCopiesStale(self);
			LOG_ONLY_ONCE("Hardware protected - unsetting LUT active")
			UnsetLUTActive(self);
		}
		else if (swapChain != NULL && ApplyLUT(self, swapChain, rects, numRects))
		{
			LOG_ONLY_ONCE("Setting LUTactive")
			SetLUTActive(self);
		}
		else
		{
			LOG_ONLY_ONCE("Un-setting LUTactive")
			UnsetLUTActive(self);
		}
	}

	NoteRenderInitFailed();   // a hook that cannot render tells the host, once (a bool read otherwise)
	return CallMinHookTrampoline(COverlayContext_Present_orig, self, overlaySwapChain, a3, rectVec, a5, a6);
}

typedef bool (CWindowContext_IsCandidateDirectFlipCompatbile_t)(void*, void*, bool);
CWindowContext_IsCandidateDirectFlipCompatbile_t* CWindowContext_IsCandidateDirectFlipCompatbile_orig = NULL;

// Check if any active processing (LUT, tonemap, FALD, or MHC stage) requires DWM composition
static bool HasActiveHookProcessing() {
	const uint32_t previewGen = g_mhcPreviewWantGen.load(std::memory_order_acquire);
	const uint32_t standingGen = g_mhcStandingWantGen.load(std::memory_order_acquire);
	if (DwmHookHasActiveWork(numLuts, false, false, previewGen, standingGen)) return true;
	AcquireSRWLockShared(&g_hookStateLock);
	bool hasTonemap = false;
	// The tonemapper only runs on a display in HDR (RenderLUT: colorMode 1). The host sends the
	// CONFIGURED flag so the hooks are installed at attach even while in SDR; a configured tonemapper
	// on an SDR display must not keep every window from direct flip. Same debounced state as RenderLUT.
	for (int i = 0; i < g_numLocalTonemap && !hasTonemap; i++) {
		if (!g_localTonemap[i].enabled) continue;
		for (int j = 0; j < g_numMonitorHdrStates; j++) {
			if (g_monitorHdrStates[j].left == g_localTonemap[i].left &&
			    g_monitorHdrStates[j].top == g_localTonemap[i].top) {
				if (g_monitorHdrStates[j].isHdr) hasTonemap = true;
				break;
			}
		}
	}
	// FALD needs the composed frame too: a monitor with the layer on must not direct-flip past the hook
	bool hasFald = false;
	if (!hasTonemap && FaldHasAnyPanelFile()) {
		for (int i = 0; i < g_numLocalFald; i++) {
			if (DwmHookFaldEnabled(g_localFald[i].flags)) { hasFald = true; break; }
		}
	}
	ReleaseSRWLockShared(&g_hookStateLock);
	return DwmHookHasActiveWork(numLuts, hasTonemap, hasFald, previewGen, standingGen);
}

bool CWindowContext_IsCandidateDirectFlipCompatbile_hook(void* self, void* a2, bool a3)
{
	DwmHookCallScope inHook(g_hookCalls);   // first statement to return: shared/dwm_hook_unload.h
	if (HasActiveHookProcessing())
	{
		return false;
	}
	return CallMinHookTrampoline(CWindowContext_IsCandidateDirectFlipCompatbile_orig, self, a2, a3);
}

typedef bool (CCompSwapChain_IsCandidateDirectFlipCompatbile_t)(void*, void*, bool);
CCompSwapChain_IsCandidateDirectFlipCompatbile_t* CCompSwapChain_IsCandidateDirectFlipCompatbile_orig = NULL;

bool CCompSwapChain_IsCandidateDirectFlipCompatbile_hook(void* self, void* a2, bool a3)
{
	DwmHookCallScope inHook(g_hookCalls);   // first statement to return: shared/dwm_hook_unload.h
	if (HasActiveHookProcessing())
	{
		return false;
	}
	return CallMinHookTrampoline(CCompSwapChain_IsCandidateDirectFlipCompatbile_orig, self, a2, a3);
}

typedef bool (CCompVisual_IsCandidateForPromotion_t)(void*, void*, void*);
CCompVisual_IsCandidateForPromotion_t* CCompVisual_IsCandidateForPromotion_orig = NULL;

bool CCompVisual_IsCandidateForPromotion_hook(void* self, void* a2, void* a3)
{
	DwmHookCallScope inHook(g_hookCalls);   // first statement to return: shared/dwm_hook_unload.h
	if (HasActiveHookProcessing())
	{
		return false;
	}
	return CallMinHookTrampoline(CCompVisual_IsCandidateForPromotion_orig, self, a2, a3);
}

typedef bool (CCompSwapChain_IsCandidateIndependentFlipCompatible_t)(void*);
CCompSwapChain_IsCandidateIndependentFlipCompatible_t* CCompSwapChain_IsCandidateIndependentFlipCompatible_orig = NULL;

bool CCompSwapChain_IsCandidateIndependentFlipCompatible_hook(void* self)
{
	DwmHookCallScope inHook(g_hookCalls);   // first statement to return: shared/dwm_hook_unload.h
	if (HasActiveHookProcessing())
	{
		return false;
	}
	return CallMinHookTrampoline(CCompSwapChain_IsCandidateIndependentFlipCompatible_orig, self);
}

// 25H2 replacement hooks for removed CWindowContext/CCompVisual/CCompSwapChain DirectFlip functions
typedef bool (COverlayContext_IsDirectFlipSupportedOnTarget_t)(void*, void*, void*);
COverlayContext_IsDirectFlipSupportedOnTarget_t* COverlayContext_IsDirectFlipSupportedOnTarget_orig = NULL;

bool COverlayContext_IsDirectFlipSupportedOnTarget_hook(void* self, void* a2, void* a3)
{
	DwmHookCallScope inHook(g_hookCalls);   // first statement to return: shared/dwm_hook_unload.h
	if (IsLUTActive(self))
	{
		return false;
	}
	return CallMinHookTrampoline(COverlayContext_IsDirectFlipSupportedOnTarget_orig, self, a2, a3);
}

typedef bool (CGlobalCompositionSurfaceInfo_IsAdvancedDirectFlipCompatible_t)(void*);
CGlobalCompositionSurfaceInfo_IsAdvancedDirectFlipCompatible_t* CGlobalCompositionSurfaceInfo_IsAdvancedDirectFlipCompatible_orig = NULL;

bool CGlobalCompositionSurfaceInfo_IsAdvancedDirectFlipCompatible_hook(void* self)
{
	DwmHookCallScope inHook(g_hookCalls);   // first statement to return: shared/dwm_hook_unload.h
	if (HasActiveHookProcessing())
	{
		return false;
	}
	return CallMinHookTrampoline(CGlobalCompositionSurfaceInfo_IsAdvancedDirectFlipCompatible_orig, self);
}

typedef bool (COverlayContext_IsCandidateDirectFlipCompatbile_t)(void*, void*, void*, void*, int, unsigned int, bool,
                                                                 bool);
typedef bool (COverlayContext_IsCandidateDirectFlipCompatbile_24h2_t)(void*, void*, void*, void*, unsigned int, bool);

COverlayContext_IsCandidateDirectFlipCompatbile_t* COverlayContext_IsCandidateDirectFlipCompatbile_orig;
COverlayContext_IsCandidateDirectFlipCompatbile_24h2_t* COverlayContext_IsCandidateDirectFlipCompatbile_orig_24h2;

bool COverlayContext_IsCandidateDirectFlipCompatbile_hook_24h2(void* self, void* a2, void* a3, void* a4, unsigned int a5,
	bool a6)
{
	DwmHookCallScope inHook(g_hookCalls);   // first statement to return: shared/dwm_hook_unload.h
	if (IsLUTActive(self))
	{
		return false;
	}
	return CallMinHookTrampoline(COverlayContext_IsCandidateDirectFlipCompatbile_orig_24h2, self, a2, a3, a4, a5, a6);
}

bool COverlayContext_IsCandidateDirectFlipCompatbile_hook(void* self, void* a2, void* a3, void* a4, int a5,
                                                          unsigned int a6, bool a7, bool a8)
{
	DwmHookCallScope inHook(g_hookCalls);   // first statement to return: shared/dwm_hook_unload.h
	if (IsLUTActive(self))
	{
		return false;
	}
	return CallMinHookTrampoline(COverlayContext_IsCandidateDirectFlipCompatbile_orig, self, a2, a3, a4, a5, a6, a7, a8);
}

typedef bool (COverlayContext_OverlaysEnabled_t)(void*);

COverlayContext_OverlaysEnabled_t* COverlayContext_OverlaysEnabled_orig  = NULL;

bool COverlayContext_OverlaysEnabled_hook(void* self)
{
	DwmHookCallScope inHook(g_hookCalls);   // first statement to return: shared/dwm_hook_unload.h
	if (IsLUTActive(self))
	{
		return false;
	}
	return CallMinHookTrampoline(COverlayContext_OverlaysEnabled_orig, self);
}

// The way out of dwm.exe (shared/dwm_hook_unload.h), on the unload thread, outside the loader lock: it can wait for
// dwm.exe's threads to leave the hook, and it can refuse. True = nobody is inside and everything is torn down: the
// caller frees the library. False = the DLL stays loaded and inert (patches restored, heartbeat closed, hooks off
// unless MinHook itself failed), and a later request tries again.
static bool UnloadNow()
{
	log_to_file("Unload requested: hooks off, then waiting for dwm.exe's threads to leave the hook");

	// Wait for the attach worker thread to finish exiting (so its CRT teardown completes before FreeLibraryAndExitThread).
	if (g_attachWorkerThread && WaitForSingleObject(g_attachWorkerThread, kDwmHookUnloadDrainMs) != WAIT_OBJECT_0) {
		log_to_file("Unload REFUSED: the attach worker thread did not end - staying loaded");
		return false;
	}

	// The hooks first, and the answer read (whoever reverted earlier may have been told no): with a hook still live
	// "nobody inside" would mean nothing the moment after it was seen. Refused here, nothing else has changed: the
	// heartbeat stays open and the hook goes on working, which is what the host must go on believing.
	if (!DisableHooksChecked()) {
		log_to_file("Unload REFUSED: the hooks could not be disabled - staying loaded, still working");
		return false;
	}
	CloseHandleOnce(&g_heartbeatEvent);
	CloseHandleOnce(&g_faldPanelLiveEvent);
	EnsurePatchesRestoredAndHooksDisabled();

	// The monitor thread: stopped and waited for until it has ENDED. Its count goes down as its last statement, but
	// its exit then still runs this image's per-thread CRT cleanup; outside the loader lock a join is possible.
	if (g_hostMonitorStopEvent) SetEvent(g_hostMonitorStopEvent);
	if (g_hostMonitorThread && WaitForSingleObject(g_hostMonitorThread, kDwmHookUnloadDrainMs) != WAIT_OBJECT_0) {
		log_to_file("Unload REFUSED: the hook's monitor thread did not end - staying loaded, inert");
		return false;
	}

	char why[224] = "";
	if (!DrainHookThreads(kDwmHookUnloadDrainMs, why, sizeof(why))) {
		char msg[352];
		sprintf_s(msg, "Unload REFUSED after %u ms: %s - staying loaded, inert", kDwmHookUnloadDrainMs, why);
		log_to_file(msg);
		return false;
	}

	TeardownAfterDrain(false);   // keep g_unloadRequestEvent open until g_unloadPrepared = true
	g_unloadPrepared.store(true, std::memory_order_release);
	log_to_file("Unload: no thread inside, resources released - unloading");
	return true;
}

// Parked from attach on { stop, the host's request }. Counted in g_hookCalls like every thread inside this DLL, except
// while it is the one that waits for the others. A request that ends in a refusal leaves it parked for the next one.
static DWORD WINAPI UnloadThreadFunc(LPVOID)
{
	for (;;) {
		HANDLE waits[2] = { g_unloadThreadStopEvent, g_unloadRequestEvent };
		if (WaitForMultipleObjects(2, waits, FALSE, INFINITE) != WAIT_OBJECT_0 + 1) break;   // stop, or the wait failed
		if (g_unloadBusyEvent) ResetEvent(g_unloadBusyEvent);
		g_hookCalls.inside.fetch_sub(1, std::memory_order_acq_rel);
		if (UnloadNow()) {
			CloseHandleOnce(&g_attachDoneEvent);
			CloseHandleOnce(&g_attachOkEvent);
			CloseHandleOnce(&g_unloadRequestEvent);
			CloseHandleOnce(&g_unloadBusyEvent);
			FreeLibraryAndExitThread(g_hModule, 0);   // does not return
		}
		g_hookCalls.inside.fetch_add(1, std::memory_order_acq_rel);
		if (g_unloadBusyEvent) SetEvent(g_unloadBusyEvent);        // the host stops waiting: still loaded
	}
	g_hookCalls.inside.fetch_sub(1, std::memory_order_acq_rel);   // last statement: DLL_PROCESS_DETACH waits for this
	return 0;
}

// Heavy attach work — runs on a worker thread OUTSIDE LdrpLoaderLock so AOB scanning, file I/O,
// MinHook thread freezes, and atomic OverlaysEnabled patching never deadlock under the loader lock.
// Returns true if the DLL should stay resident (even in hookLevel=0 inert mode), false on failure.
// On failure, `keepLoaded` is set true if a dwm.exe thread could not be drained out of a partially
// enabled hook (the DLL must remain mapped and inert rather than unmapping code under that thread).
static bool AttachWorkerBody(bool& keepLoaded)
{
	keepLoaded = false;
	log_to_file("AttachWorker: started (outside loader lock)");
	{
		char msg[MAX_PATH + 32];
		snprintf(msg, sizeof(msg), "Hook folder: %s", g_hookDirs.root[0] ? g_hookDirs.root : "(unknown: no files)");
		log_to_file(msg);
	}
	HMODULE dwmcore = GetModuleHandleW(L"dwmcore.dll");
	if (!dwmcore) {
		log_to_file("ERROR: dwmcore.dll not found — cannot set up hooks");
		return false;
	}
	MODULEINFO moduleInfo;
	if (!GetModuleInformation(GetCurrentProcess(), dwmcore, &moduleInfo, sizeof moduleInfo)) {
		log_to_file("ERROR: GetModuleInformation failed for dwmcore.dll");
		return false;
	}

	OSVERSIONINFOEX versionInfo;
	ZeroMemory(&versionInfo, sizeof OSVERSIONINFOEX);
	versionInfo.dwOSVersionInfoSize = sizeof OSVERSIONINFOEX;
	versionInfo.dwBuildNumber = 22000;

	OSVERSIONINFOEX versionInfo24h2;
	ZeroMemory(&versionInfo24h2, sizeof OSVERSIONINFOEX);
	versionInfo24h2.dwOSVersionInfoSize = sizeof OSVERSIONINFOEX;
	versionInfo24h2.dwBuildNumber = 26100;

	OSVERSIONINFOEX versionInfo25h2;
	ZeroMemory(&versionInfo25h2, sizeof OSVERSIONINFOEX);
	versionInfo25h2.dwOSVersionInfoSize = sizeof OSVERSIONINFOEX;
	versionInfo25h2.dwBuildNumber = 26200;

	ULONGLONG dwlConditionMask = 0;
	VER_SET_CONDITION(dwlConditionMask, VER_BUILDNUMBER, VER_GREATER_EQUAL);

	if (VerifyVersionInfo(&versionInfo25h2, VER_BUILDNUMBER, dwlConditionMask))
	{
		isWindows11_25h2 = true;
	}
	else if (VerifyVersionInfo(&versionInfo24h2, VER_BUILDNUMBER, dwlConditionMask))
	{
		// OS build 26100..26199. 24H2 and 25H2 share cumulative updates, so a patched 24H2 runs the same
		// dwmcore.dll as 25H2 (26200 is an enablement package): the OS build does not say which code this
		// dwmcore is. When the 25H2 set's anchors resolve, take the 25H2 path; otherwise the 24H2 path as
		// before. Builds >= 26200 never reach this branch.
		if (Dwmcore25h2AnchorsResolve((const unsigned char*)dwmcore, moduleInfo.SizeOfImage))
		{
			isWindows11_25h2 = true;
			log_to_file("OS build 26100.x, but this dwmcore carries the 25H2 code: taking the 25H2 path");
		}
		else
		{
			isWindows11_24h2 = true;
		}
	}
	else if (VerifyVersionInfo(&versionInfo, VER_BUILDNUMBER, dwlConditionMask))
	{
		isWindows11 = true;
	}
	else
	{
		isWindows11 = false;
	}

	// Read monitor metadata written by the injector (DXGI can't run inside DWM)
	{
		char monitorsPath[MAX_PATH] = {0};
		DwmHookStagePathA(DWM_HOOK_MONITORS_FILE_A, monitorsPath, sizeof(monitorsPath));
		FILE* mf = NULL;
		if (monitorsPath[0] && fopen_s(&mf, monitorsPath, "r") == 0 && mf) {
			int count = 0;
			if (fscanf_s(mf, "%d", &count) == 1) {
				for (int i = 0; i < count && g_numMonitorHdrStates < 16; i++) {
					int left, top, w, h, bpc, hdr;
					if (fscanf_s(mf, "%d %d %d %d %d %d", &left, &top, &w, &h, &bpc, &hdr) == 6) {
						auto& ms = g_monitorHdrStates[g_numMonitorHdrStates];
						ms.left = left; ms.top = top;
						ms.width = (UINT)w; ms.height = (UINT)h;
						ms.bpc = (UINT)bpc; ms.isHdr = (hdr != 0);

						char msg[256];
						snprintf(msg, sizeof(msg), "monitors.dat: (%d,%d) %s bpc=%u %ux%u",
							left, top, ms.isHdr ? "HDR" : "SDR", ms.bpc, ms.width, ms.height);
						log_to_file(msg);

						g_numMonitorHdrStates++;
					}
				}
			}
			fclose(mf);
			char msg[64];
			snprintf(msg, sizeof(msg), "Loaded %d monitors from monitors.dat", g_numMonitorHdrStates);
			log_to_file(msg);
		} else {
			log_to_file("WARNING: monitors.dat not found, position matching disabled");
		}
		g_hdrStatesDetected = true;
		// Twin-panel routing pins persisted by this dwm.exe's previous injection (25H2).
		LoadRoutingPins();
	}

			// Open shared memory for live IPC from host
			{
				g_sharedMemHandle = OpenFileMappingW(FILE_MAP_READ, FALSE, DWM_HOOK_CONFIG_NAME);
				if (g_sharedMemHandle) {
					// Head + FALD tuning tail; an older host's mapping is the 464-byte head only, and
					// then starfield runs on its defaults.
					g_sharedConfig = (const DwmHookSharedConfig*)MapViewOfFile(
						g_sharedMemHandle, FILE_MAP_READ, 0, 0, sizeof(DwmHookSharedConfigEx));
					g_sharedHasTail = (g_sharedConfig != NULL);
					if (!g_sharedConfig)
						g_sharedConfig = (const DwmHookSharedConfig*)MapViewOfFile(
							g_sharedMemHandle, FILE_MAP_READ, 0, 0, sizeof(DwmHookSharedConfig));
					if (g_sharedConfig) {
						log_to_file(g_sharedHasTail ? "Shared memory opened OK (with FALD tuning tail)"
						                            : "Shared memory opened OK (head only: FALD tuning at defaults)");
						// Initial read of tonemap params
						UpdateLocalTonemapFromShared();
					} else {
						log_to_file("WARNING: MapViewOfFile failed for shared memory");
						CloseHandle(g_sharedMemHandle);
						g_sharedMemHandle = NULL;
					}
				} else {
					log_to_file("WARNING: Shared memory not available — live tonemap IPC disabled");
				}
			}

			// The four branch scans below (and the 25H2 dedicated OverlaysEnabled pass) have COPIES in
			// src/dwmcore_scan.cpp (the host's pre-flight and the offline pattern audit, which run them over a
			// dwmcore.dll file read as data). Change a loop here, change it there; the patterns themselves have one
			// source, shared/dwm_hook_patterns.h.
			if (isWindows11_25h2)
			{
				for (size_t i = 0; i <= moduleInfo.SizeOfImage - sizeof COverlayContext_OverlaysEnabled_bytes_w11_25h2; i++)
				{
					unsigned char* address = (unsigned char*)dwmcore + i;
					if (!COverlayContext_Present_orig_24h2 && sizeof COverlayContext_Present_bytes_w11_25h2 <= moduleInfo.
						SizeOfImage - i && !aob_match_inverse(address, COverlayContext_Present_bytes_w11_25h2,
							sizeof COverlayContext_Present_bytes_w11_25h2))
					{
						COverlayContext_Present_orig_24h2 = (COverlayContext_Present_24h2_t*)address;
						COverlayContext_Present_real_orig_24h2 = COverlayContext_Present_orig_24h2;
					}
					else if (!COverlayContext_IsCandidateDirectFlipCompatbile_orig_24h2 && sizeof
						COverlayContext_IsCandidateDirectFlipCompatbile_bytes_w11_25h2 <= moduleInfo.SizeOfImage - i && !
						aob_match_inverse(
							address, COverlayContext_IsCandidateDirectFlipCompatbile_bytes_w11_25h2,
							sizeof COverlayContext_IsCandidateDirectFlipCompatbile_bytes_w11_25h2))
					{
						COverlayContext_IsCandidateDirectFlipCompatbile_orig_24h2 = (
							COverlayContext_IsCandidateDirectFlipCompatbile_24h2_t*)address;
					}
					else if (!CWindowContext_IsCandidateDirectFlipCompatbile_orig && sizeof CWindowContext_IsCandidateDirectFlipCompatible_bytes_w11_25h2
						<= moduleInfo.SizeOfImage - i && !aob_match_inverse(
							address, CWindowContext_IsCandidateDirectFlipCompatible_bytes_w11_25h2,
							sizeof CWindowContext_IsCandidateDirectFlipCompatible_bytes_w11_25h2))
					{
						CWindowContext_IsCandidateDirectFlipCompatbile_orig = (CWindowContext_IsCandidateDirectFlipCompatbile_t*)address;
					}
					else if (!CCompSwapChain_IsCandidateDirectFlipCompatbile_orig && sizeof CCompSwapChain_IsCandidateDirectFlipCompatible_bytes_w11_25h2
						<= moduleInfo.SizeOfImage - i && !aob_match_inverse(
							address, CCompSwapChain_IsCandidateDirectFlipCompatible_bytes_w11_25h2,
							sizeof CCompSwapChain_IsCandidateDirectFlipCompatible_bytes_w11_25h2))
					{
						CCompSwapChain_IsCandidateDirectFlipCompatbile_orig = (CCompSwapChain_IsCandidateDirectFlipCompatbile_t*)address;
					}
					else if (!CCompVisual_IsCandidateForPromotion_orig && sizeof CCompVisual_IsCandidateForPromotion_bytes_w11_25h2
						<= moduleInfo.SizeOfImage - i && !aob_match_inverse(
							address, CCompVisual_IsCandidateForPromotion_bytes_w11_25h2,
							sizeof CCompVisual_IsCandidateForPromotion_bytes_w11_25h2))
					{
						CCompVisual_IsCandidateForPromotion_orig = (CCompVisual_IsCandidateForPromotion_t*)address;
					}
					else if (!COverlayContext_IsDirectFlipSupportedOnTarget_orig && sizeof COverlayContext_IsDirectFlipSupportedOnTarget_bytes_w11_25h2
						<= moduleInfo.SizeOfImage - i && !aob_match_inverse(
							address, COverlayContext_IsDirectFlipSupportedOnTarget_bytes_w11_25h2,
							sizeof COverlayContext_IsDirectFlipSupportedOnTarget_bytes_w11_25h2))
					{
						COverlayContext_IsDirectFlipSupportedOnTarget_orig = (COverlayContext_IsDirectFlipSupportedOnTarget_t*)address;
					}
					else if (!CGlobalCompositionSurfaceInfo_IsAdvancedDirectFlipCompatible_orig && sizeof CGlobalCompositionSurfaceInfo_IsAdvancedDirectFlipCompatible_bytes_w11_25h2
						<= moduleInfo.SizeOfImage - i && !aob_match_inverse(
							address, CGlobalCompositionSurfaceInfo_IsAdvancedDirectFlipCompatible_bytes_w11_25h2,
							sizeof CGlobalCompositionSurfaceInfo_IsAdvancedDirectFlipCompatible_bytes_w11_25h2))
					{
						CGlobalCompositionSurfaceInfo_IsAdvancedDirectFlipCompatible_orig = (CGlobalCompositionSurfaceInfo_IsAdvancedDirectFlipCompatible_t*)address;
					}
					else if (!COverlayContext_OverlaysEnabled_orig && sizeof COverlayContext_OverlaysEnabled_bytes_w11_25h2
						<= moduleInfo.SizeOfImage - i && !aob_match_inverse(
							address, COverlayContext_OverlaysEnabled_bytes_w11_25h2,
							sizeof COverlayContext_OverlaysEnabled_bytes_w11_25h2))
					{
						COverlayContext_OverlaysEnabled_orig = (COverlayContext_OverlaysEnabled_t*)address;




						int rip_offset = *(int*)(address + 2);
						int* candidatePtr = (int*)(address + 7 + rip_offset);
						// Validate computed address is within dwmcore.dll image range
						if ((unsigned char*)candidatePtr >= (unsigned char*)dwmcore &&
							(unsigned char*)candidatePtr < (unsigned char*)dwmcore + moduleInfo.SizeOfImage)
						{
							g_pOverlayTestMode = candidatePtr;

							ResolveDisableIndependentFlip((const unsigned char*)dwmcore,
								moduleInfo.SizeOfImage, candidatePtr);
						}
						else
						{
							g_pOverlayTestMode = NULL;
							LOG_ONLY_ONCE("WARNING: g_pOverlayTestMode address outside dwmcore.dll range — skipped");
						}



						// CCompSwapChain_IsCandidateIndependentFlipCompatible: not scanned on
						// 25H2 — DisableIndependentFlip=1 handles independent flip suppression.
					}
					if (COverlayContext_Present_orig_24h2 && COverlayContext_IsCandidateDirectFlipCompatbile_orig_24h2 &&
						COverlayContext_OverlaysEnabled_orig)
					{
						break;
					}
				}
			{
					// PDB-derived fallback: if AOB scan missed OverlaysEnabled,
					// OverlayTestMode, or DisableIndependentFlip, resolve them from
					// known RVAs (dwmcore.dll 10.0.26100.8115, KB5089549).
					// Fallback: if the main else-if chain missed OverlaysEnabled
					// (can happen when chain order prevents match), do a dedicated pass.
					if (!COverlayContext_OverlaysEnabled_orig && moduleInfo.SizeOfImage >= 17) {
						for (size_t j = 0; j < moduleInfo.SizeOfImage - 17; j++) {
							unsigned char* c = (unsigned char*)dwmcore + j;
							if (c[0] == 0x83 && c[1] == 0x3D &&
							    c[6] == 0x05 && c[7] == 0x74 && c[8] == 0x09 &&
							    c[9] == 0x83 && c[10] == 0x79 && c[11] == 0x28 &&
							    c[12] == 0x01 && c[13] == 0x0F && c[14] == 0x97 &&
							    c[15] == 0xC0 && c[16] == 0xC3)
							{
								COverlayContext_OverlaysEnabled_orig = (COverlayContext_OverlaysEnabled_t*)c;
								log_to_file("OverlaysEnabled found via dedicated scan");

								int rip_offset = *(int*)(c + 2);
								int* otmCandidate = (int*)(c + 7 + rip_offset);
								if ((unsigned char*)otmCandidate >= (unsigned char*)dwmcore &&
								    (unsigned char*)otmCandidate < (unsigned char*)dwmcore + moduleInfo.SizeOfImage)
								{
									g_pOverlayTestMode = otmCandidate;
									ResolveDisableIndependentFlip((const unsigned char*)dwmcore,
										moduleInfo.SizeOfImage, otmCandidate);
								}
								break;
							}
						}
						if (!COverlayContext_OverlaysEnabled_orig)
							log_to_file("WARNING: OverlaysEnabled not found");
					}
				}
			}
			else if (isWindows11_24h2)
			{
				for (size_t i = 0; i <= moduleInfo.SizeOfImage - sizeof COverlayContext_OverlaysEnabled_bytes_relative_w11_24h2; i++)
				{
					unsigned char* address = (unsigned char*)dwmcore + i;
					if (!COverlayContext_Present_orig_24h2 && sizeof COverlayContext_Present_bytes_w11_24h2 <= moduleInfo.
						SizeOfImage - i && !aob_match_inverse(address, COverlayContext_Present_bytes_w11_24h2,
							sizeof COverlayContext_Present_bytes_w11_24h2))
					{
						COverlayContext_Present_orig_24h2 = (COverlayContext_Present_24h2_t*)address;
						COverlayContext_Present_real_orig_24h2 = COverlayContext_Present_orig_24h2;
					}
					else if (!COverlayContext_IsCandidateDirectFlipCompatbile_orig_24h2 && sizeof
						COverlayContext_IsCandidateDirectFlipCompatbile_bytes_w11_24h2 <= moduleInfo.SizeOfImage - i && !
						aob_match_inverse(
							address, COverlayContext_IsCandidateDirectFlipCompatbile_bytes_w11_24h2,
							sizeof COverlayContext_IsCandidateDirectFlipCompatbile_bytes_w11_24h2))
					{
						COverlayContext_IsCandidateDirectFlipCompatbile_orig_24h2 = (
							COverlayContext_IsCandidateDirectFlipCompatbile_24h2_t*)address;
					}
					else if (!COverlayContext_OverlaysEnabled_orig && sizeof COverlayContext_OverlaysEnabled_bytes_relative_w11_24h2
						<= moduleInfo.SizeOfImage - i && !aob_match_inverse(
							address, COverlayContext_OverlaysEnabled_bytes_relative_w11_24h2,
							sizeof COverlayContext_OverlaysEnabled_bytes_relative_w11_24h2))
					{


						COverlayContext_OverlaysEnabled_orig = (COverlayContext_OverlaysEnabled_t*)get_relative_address(address, 1, 5);
					}
					if (COverlayContext_Present_orig_24h2 && COverlayContext_IsCandidateDirectFlipCompatbile_orig_24h2 &&
						COverlayContext_OverlaysEnabled_orig)
					{
						break;
					}
				}
			}
			else if (isWindows11)
			{
				for (size_t i = 0; i <= moduleInfo.SizeOfImage - sizeof COverlayContext_OverlaysEnabled_bytes_w11; i++)
				{
					unsigned char* address = (unsigned char*)dwmcore + i;
					if (!COverlayContext_Present_orig && sizeof COverlayContext_Present_bytes_w11 <= moduleInfo.
						SizeOfImage - i && !aob_match_inverse(address, COverlayContext_Present_bytes_w11,
						                                      sizeof COverlayContext_Present_bytes_w11))
					{
						COverlayContext_Present_orig = (COverlayContext_Present_t*)address;
						COverlayContext_Present_real_orig = COverlayContext_Present_orig;
					}
					else if (!COverlayContext_IsCandidateDirectFlipCompatbile_orig && sizeof
						COverlayContext_IsCandidateDirectFlipCompatbile_bytes_w11 <= moduleInfo.SizeOfImage - i && !
						aob_match_inverse(
							address, COverlayContext_IsCandidateDirectFlipCompatbile_bytes_w11,
							sizeof COverlayContext_IsCandidateDirectFlipCompatbile_bytes_w11))
					{
						COverlayContext_IsCandidateDirectFlipCompatbile_orig = (
							COverlayContext_IsCandidateDirectFlipCompatbile_t*)address;
					}
					else if (!COverlayContext_OverlaysEnabled_orig && sizeof COverlayContext_OverlaysEnabled_bytes_w11
						<= moduleInfo.SizeOfImage - i && !aob_match_inverse(
							address, COverlayContext_OverlaysEnabled_bytes_w11,
							sizeof COverlayContext_OverlaysEnabled_bytes_w11))
					{
						COverlayContext_OverlaysEnabled_orig = (COverlayContext_OverlaysEnabled_t*)address;
					}
					if (COverlayContext_Present_orig && COverlayContext_IsCandidateDirectFlipCompatbile_orig &&
						COverlayContext_OverlaysEnabled_orig)
					{
						break;
					}
				}

				DWORD rev;
				DWORD revSize = sizeof(rev);
				RegGetValueA(HKEY_LOCAL_MACHINE, "SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", "UBR", RRF_RT_DWORD,
				             NULL, &rev, &revSize);

				if (rev >= 706)
				{

				}
			}
			else
			{
				for (size_t i = 0; i <= moduleInfo.SizeOfImage - sizeof(COverlayContext_Present_bytes); i++)
				{
					unsigned char* address = (unsigned char*)dwmcore + i;
					if (!COverlayContext_Present_orig && !memcmp(address, COverlayContext_Present_bytes,
					                                             sizeof(COverlayContext_Present_bytes)))
					{
						COverlayContext_Present_orig = (COverlayContext_Present_t*)address;
						COverlayContext_Present_real_orig = COverlayContext_Present_orig;
					}
					else if (!COverlayContext_IsCandidateDirectFlipCompatbile_orig && !memcmp(
						address, COverlayContext_IsCandidateDirectFlipCompatbile_bytes,
						sizeof(COverlayContext_IsCandidateDirectFlipCompatbile_bytes)))
					{
						static int found = 0;
						found++;
						if (found == 2)
						{
							COverlayContext_IsCandidateDirectFlipCompatbile_orig = (
								COverlayContext_IsCandidateDirectFlipCompatbile_t*)(address - 0xa);
						}
					}
					else if (!COverlayContext_OverlaysEnabled_orig && !memcmp(
						address, COverlayContext_OverlaysEnabled_bytes, sizeof(COverlayContext_OverlaysEnabled_bytes)))
					{
						COverlayContext_OverlaysEnabled_orig = (COverlayContext_OverlaysEnabled_t*)(address - 0x7);
					}
					if (COverlayContext_Present_orig && COverlayContext_IsCandidateDirectFlipCompatbile_orig &&
						COverlayContext_OverlaysEnabled_orig)
					{
						break;
					}
				}
			}

			char lutFolderPath[MAX_PATH] = {0};
			strcpy_s(lutFolderPath, g_hookDirs.stage);   // luts\ of the hook folder ("" = unknown: AddLUTs fails)
			if (!lutFolderPath[0] || !AddLUTs(lutFolderPath))
			{
				log_to_file("AddLUTs FAILED — unloading");
				return false;
			}
			// FALD panel parameter files, from the subdirectory beside the .cube files. Read here and
			// only here: the host deletes the whole staging directory after g_attachDoneEvent is signaled.
			// A missing or unreadable file is not fatal — the layer simply stays off for that monitor.
			FaldLoadPanelFiles(lutFolderPath);
			// Read host.pid now before the host cleans up the staging directory.
			g_hostPid = ReadHostPid(&g_hostAliveMutexOffered);
			{
				char msg[256];
				snprintf(msg, sizeof(msg), "AddLUTs OK: numLuts=%d hooks=%s",
					numLuts, (COverlayContext_Present_orig_24h2 ? "24h2" :
					          (COverlayContext_Present_orig ? "pre-24h2" : "none")));
				log_to_file(msg);
			}
			// Activate hooks if we have LUTs OR tonemap enabled via shared memory
			bool hasTonemapViaShared = false;
			for (int ti = 0; ti < g_numLocalTonemap; ti++) {
				if (g_localTonemap[ti].enabled) { hasTonemapViaShared = true; break; }
			}
			// FALD panel files and standing/preview MHC stages are work too: a FALD-only or standing-MHC-only
			// setup (no .cube, tonemap off) must still install the hooks.
			bool hasActiveWork = DwmHookHasActiveWork(
				numLuts, hasTonemapViaShared, FaldHasAnyPanelFile(),
				g_mhcPreviewWantGen.load(std::memory_order_acquire),
				g_mhcStandingWantGen.load(std::memory_order_acquire));

			if (hasActiveWork && (COverlayContext_Present_orig || COverlayContext_Present_orig_24h2))

			{
				if (MH_Initialize() != MH_OK) {
					log_to_file("ERROR: MH_Initialize failed");
					return false;
				}
				MH_STATUS mhStatus;

				// Read hook level override before creating hooks.
				// 0=none, 1=Present, 2=+IsCandidateDirectFlip, 3=+fallback DirectFlip,
				// 4=+OverlayTestMode=5+OverlaysEnabled, 5=OverlaysEnabled via MinHook
				{
					// In the hook folder's root: only an administrator can put it there (no ACL edit needed: the
					// folder's inherited ACEs let dwm.exe read it).
					char hlPath[MAX_PATH] = {0};
					DwmHookRootPathA(DWM_HOOK_LEVEL_FLAG_A, hlPath, sizeof(hlPath));
					FILE* hlf = NULL;
					if (hlPath[0] && fopen_s(&hlf, hlPath, "r") == 0 && hlf) {
						char buf[16] = {0};
						size_t n = fread(buf, 1, sizeof(buf) - 1, hlf);
						if (n >= 1 && buf[0] >= '0' && buf[0] <= '5') {
							g_hookLevel = buf[0] - '0';
							bool o = strchr(buf + 1, 'o') != NULL;
							bool d = strchr(buf + 1, 'd') != NULL;
							bool e = strchr(buf + 1, 'e') != NULL;
							g_diagNoLutDraw = strchr(buf + 1, 'n') != NULL;
							if (o || d || e) {
								g_l4OverlayTestMode = o;
								g_l4DisableIFlip = d;
								g_l4OverlaysEnabledForceTrue = e;
							}
						}
						fclose(hlf);
					}
					{
						DWORD v = 0, cb = sizeof(v);
						if (RegGetValueW(HKEY_LOCAL_MACHINE,
						        L"SYSTEM\\CurrentControlSet\\Control\\GraphicsDrivers",
						        L"HwSchMode", RRF_RT_REG_DWORD, NULL, &v, &cb) == ERROR_SUCCESS)
							g_hwSchMode = (int)v;
					}
					char msg[192];
					snprintf(msg, sizeof(msg),
						"DIAG: hookLevel=%d (0=none..5=all) l4: otm=%d diflip=%d ovEnForceTrue=%d noDraw=%d | HwSchMode=%d",
						g_hookLevel, g_l4OverlayTestMode ? 1 : 0, g_l4DisableIFlip ? 1 : 0,
						g_l4OverlaysEnabledForceTrue ? 1 : 0, g_diagNoLutDraw ? 1 : 0, g_hwSchMode);
					log_to_file(msg);
				}

				if (g_hookLevel >= 1) {
					if (!isWindows11_24h2 && !isWindows11_25h2)
						mhStatus = HookCreateTracked((PVOID)COverlayContext_Present_orig, (PVOID)COverlayContext_Present_hook,
									  (PVOID*)&COverlayContext_Present_orig);
					else
						mhStatus = HookCreateTracked((PVOID)COverlayContext_Present_orig_24h2, (PVOID)COverlayContext_Present_hook_24h2,
							(PVOID*)&COverlayContext_Present_orig_24h2);
					if (mhStatus != MH_OK) {
						log_to_file("ERROR: MH_CreateHook failed for COverlayContext::Present");
						HookUninitialize();
						return false;
					}
					LOG_ONLY_ONCE("Hook L1: Present")
				}

				if (g_hookLevel >= 2) {
					if (!isWindows11_24h2 && !isWindows11_25h2)
						mhStatus = HookCreateTracked((PVOID)COverlayContext_IsCandidateDirectFlipCompatbile_orig,
									  (PVOID)COverlayContext_IsCandidateDirectFlipCompatbile_hook,
									  (PVOID*)&COverlayContext_IsCandidateDirectFlipCompatbile_orig);
					else
						mhStatus = HookCreateTracked((PVOID)COverlayContext_IsCandidateDirectFlipCompatbile_orig_24h2,
							(PVOID)COverlayContext_IsCandidateDirectFlipCompatbile_hook_24h2,
							(PVOID*)&COverlayContext_IsCandidateDirectFlipCompatbile_orig_24h2);
					if (mhStatus != MH_OK) {
						log_to_file("ERROR: MH_CreateHook failed for IsCandidateDirectFlipCompatible");
					}
					LOG_ONLY_ONCE("Hook L2: IsCandidateDirectFlipCompatible")
				}

				if (g_hookLevel >= 3) {
				if (CWindowContext_IsCandidateDirectFlipCompatbile_orig)
				{
					mhStatus = HookCreateTracked((PVOID)CWindowContext_IsCandidateDirectFlipCompatbile_orig,
						(PVOID)CWindowContext_IsCandidateDirectFlipCompatbile_hook,
						(PVOID*)&CWindowContext_IsCandidateDirectFlipCompatbile_orig);
					if (mhStatus == MH_OK) {
						LOG_ONLY_ONCE("Hooked CWindowContext::IsCandidateDirectFlipCompatible")
					} else {
						LOG_ONLY_ONCE("FAILED to hook CWindowContext::IsCandidateDirectFlipCompatible")
					}
				}
				else {
					LOG_ONLY_ONCE("FAILED to find CWindowContext::IsCandidateDirectFlipCompatible")
				}

				if (CCompSwapChain_IsCandidateIndependentFlipCompatible_orig)
				{
					mhStatus = HookCreateTracked((PVOID)CCompSwapChain_IsCandidateIndependentFlipCompatible_orig,
						(PVOID)CCompSwapChain_IsCandidateIndependentFlipCompatible_hook,
						(PVOID*)&CCompSwapChain_IsCandidateIndependentFlipCompatible_orig);
					if (mhStatus == MH_OK) {
						LOG_ONLY_ONCE("Hooked CCompSwapChain::IsCandidateIndependentFlipCompatible")
					} else {
						LOG_ONLY_ONCE("FAILED to hook CCompSwapChain::IsCandidateIndependentFlipCompatible")
					}
				}
				else {
					LOG_ONLY_ONCE("FAILED to find CCompSwapChain::IsCandidateIndependentFlipCompatible")
				}

				if (CCompSwapChain_IsCandidateDirectFlipCompatbile_orig)
				{
					mhStatus = HookCreateTracked((PVOID)CCompSwapChain_IsCandidateDirectFlipCompatbile_orig,
						(PVOID)CCompSwapChain_IsCandidateDirectFlipCompatbile_hook,
						(PVOID*)&CCompSwapChain_IsCandidateDirectFlipCompatbile_orig);
					if (mhStatus == MH_OK) {
						LOG_ONLY_ONCE("Hooked CCompSwapChain::IsCandidateDirectFlipCompatible")
					} else {
						LOG_ONLY_ONCE("FAILED to hook CCompSwapChain::IsCandidateDirectFlipCompatible")
					}
				}
				else {
					LOG_ONLY_ONCE("FAILED to find CCompSwapChain::IsCandidateDirectFlipCompatible")
				}

				if (CCompVisual_IsCandidateForPromotion_orig)
				{
					mhStatus = HookCreateTracked((PVOID)CCompVisual_IsCandidateForPromotion_orig,
						(PVOID)CCompVisual_IsCandidateForPromotion_hook,
						(PVOID*)&CCompVisual_IsCandidateForPromotion_orig);
					if (mhStatus == MH_OK) {
						LOG_ONLY_ONCE("Hooked CCompVisual::IsCandidateForPromotion")
					} else {
						LOG_ONLY_ONCE("FAILED to hook CCompVisual::IsCandidateForPromotion")
					}
				}
				else {
					LOG_ONLY_ONCE("FAILED to find CCompVisual::IsCandidateForPromotion")
				}
				} // g_hookLevel >= 3

				if (g_hookLevel < 3)
				{
					LOG_ONLY_ONCE("Hook L3: fallback DirectFlip hooks SKIPPED (hookLevel < 3)")
				}
				else
				{
					if (COverlayContext_IsDirectFlipSupportedOnTarget_orig)
					{
						mhStatus = HookCreateTracked((PVOID)COverlayContext_IsDirectFlipSupportedOnTarget_orig,
							(PVOID)COverlayContext_IsDirectFlipSupportedOnTarget_hook,
							(PVOID*)&COverlayContext_IsDirectFlipSupportedOnTarget_orig);
						if (mhStatus == MH_OK) {
							LOG_ONLY_ONCE("Hooked COverlayContext::IsDirectFlipSupportedOnTarget")
						} else {
							LOG_ONLY_ONCE("FAILED to hook COverlayContext::IsDirectFlipSupportedOnTarget")
						}
					}
					else {
						LOG_ONLY_ONCE("FAILED to find COverlayContext::IsDirectFlipSupportedOnTarget")
					}

					if (CGlobalCompositionSurfaceInfo_IsAdvancedDirectFlipCompatible_orig)
					{
						mhStatus = HookCreateTracked((PVOID)CGlobalCompositionSurfaceInfo_IsAdvancedDirectFlipCompatible_orig,
							(PVOID)CGlobalCompositionSurfaceInfo_IsAdvancedDirectFlipCompatible_hook,
							(PVOID*)&CGlobalCompositionSurfaceInfo_IsAdvancedDirectFlipCompatible_orig);
						if (mhStatus == MH_OK) {
							LOG_ONLY_ONCE("Hooked CGlobalCompositionSurfaceInfo::IsAdvancedDirectFlipCompatible")
						} else {
							LOG_ONLY_ONCE("FAILED to hook CGlobalCompositionSurfaceInfo::IsAdvancedDirectFlipCompatible")
						}
					}
					else {
						LOG_ONLY_ONCE("FAILED to find CGlobalCompositionSurfaceInfo::IsAdvancedDirectFlipCompatible")
					}
				}

				if (g_pOverlayTestMode != NULL && g_hookLevel >= 4 && g_l4OverlayTestMode)
				{
					__try { g_savedOverlayTestMode = *g_pOverlayTestMode; *g_pOverlayTestMode = 5; g_overlayTestModePatched = true; }
					__except (EXCEPTION_EXECUTE_HANDLER) { g_pOverlayTestMode = NULL; }
					LOG_ONLY_ONCE("Forced OverlayTestMode to 5")
				}
				else if (g_pOverlayTestMode == NULL) {
					LOG_ONLY_ONCE("WARNING: g_pOverlayTestMode not found")
				}

				// DisableIndependentFlip: 25H2-only (replaces 4 removed DirectFlip functions).
				// Validate page is writable before patching.
				if (g_pDisableIndependentFlip != NULL && isWindows11_25h2 && g_hookLevel >= 4 && g_l4DisableIFlip)
				{
					MEMORY_BASIC_INFORMATION mbi = {};
					if (VirtualQuery(g_pDisableIndependentFlip, &mbi, sizeof(mbi)) &&
					    (mbi.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_WRITECOPY)))
					{
						__try { g_savedDisableIndependentFlip = *g_pDisableIndependentFlip; *g_pDisableIndependentFlip = 1; g_disableIndependentFlipPatched = true; }
						__except (EXCEPTION_EXECUTE_HANDLER) { g_pDisableIndependentFlip = NULL; }
						LOG_ONLY_ONCE("Forced DisableIndependentFlip = 1")
					} else {
						g_pDisableIndependentFlip = NULL;
						LOG_ONLY_ONCE("WARNING: DisableIndependentFlip page not writable — skipped")
					}
				}

				// OverlaysEnabled hook: on 25H2+ use inline-patch (MinHook trampoline
				// crashes on dwmcore.dll >= 26200.8457). On older builds, use MinHook.
				if (g_hookLevel >= 5) {
					// Level 5: force MinHook (diagnostic — known to crash on 25H2+)
					if (COverlayContext_OverlaysEnabled_orig) {
						HookCreateTracked((PVOID)COverlayContext_OverlaysEnabled_orig, (PVOID)COverlayContext_OverlaysEnabled_hook,
						              (PVOID*)&COverlayContext_OverlaysEnabled_orig);
						LOG_ONLY_ONCE("Hook L5: OverlaysEnabled (MinHook)")
					}
				}
				else if (isWindows11_25h2 && g_hookLevel >= 4 && g_disableIndependentFlipPatched && !g_l4OverlaysEnabledForceTrue)
				{
					// Opt-in "4od": OverlaysEnabled left original. On 25H2 this lets full-monitor windows
					// bypass DWM composition — the LUT no longer applies to them, but they get
					// Independent-Flip-class pacing under HAGS. NOT production (see the
					// g_l4OverlaysEnabledForceTrue comment); only for clients that apply the cube themselves.
					LOG_ONLY_ONCE("OverlaysEnabled left ORIGINAL (opt-in '4od': full-monitor windows bypass DWM — no LUT on them)")
				}
				else if (isWindows11_25h2 && g_hookLevel >= 4 && COverlayContext_OverlaysEnabled_orig != NULL)
				{
					// 25H2 production: inline-patch OverlaysEnabled atomically with threads frozen outside [func, func+17)
					// and without writing 0xCC to bytes 3..16. MinHook trampoline crashes on KB5089549+.
					// If DisableIndependentFlip was patched: return TRUE (iFlip suppressed globally;
					// full-monitor windows stay composed so the LUT covers them).
					// If not: return FALSE (fail-safe: force composition, same effect as the
					// pre-25H2 MinHook hook).
					unsigned char* func = (unsigned char*)COverlayContext_OverlaysEnabled_orig;
					if (func[0] == 0x83 && func[1] == 0x3D && func[6] == 0x05 &&
					    func[7] == 0x74 && func[8] == 0x09)
					{
						const unsigned char patch[3] = { 0xB0, (unsigned char)(g_disableIndependentFlipPatched ? 0x01 : 0x00), 0xC3 };
						if (PatchOverlaysEnabledSafely(func, patch, true)) {
							g_overlaysEnabledPatchAddr = func;
							LOG_ONLY_ONCE(g_disableIndependentFlipPatched
								? "OverlaysEnabled inline-patched atomically (mov al,1; ret)"
								: "OverlaysEnabled inline-patched atomically (mov al,0; ret) — DisableIndependentFlip unavailable")
						} else {
							LOG_ONLY_ONCE("WARNING: OverlaysEnabled atomic inline-patch skipped (thread busy or freeze failed)")
						}
					}
				}
				else if (!isWindows11_25h2 && g_hookLevel >= 4 && COverlayContext_OverlaysEnabled_orig != NULL)
				{
					// Pre-25H2: MinHook works fine on older OverlaysEnabled functions
					HookCreateTracked((PVOID)COverlayContext_OverlaysEnabled_orig, (PVOID)COverlayContext_OverlaysEnabled_hook,
					              (PVOID*)&COverlayContext_OverlaysEnabled_orig);
					LOG_ONLY_ONCE("Hooked OverlaysEnabled (MinHook)")
				}

				if (g_hookLevel == 0) {
					LOG_ONLY_ONCE("DIAG: hookLevel=0 — no hooks activated, memory patches only")
					HookUninitialize();
					// No hooks, no unload thread: nobody would serve a request. The host's FreeLibrary is safe here.
					CloseHandleOnce(&g_unloadRequestEvent);
					return true;  // Inert mode: stay loaded, skip heartbeat + host monitor
				}
				// The monitor thread's events exist before a hook can run: the first present may report a failed
				// initialisation (NoteRenderInitFailed) before the thread below is created.
				g_hostMonitorStopEvent = CreateEvent(NULL, TRUE, FALSE, NULL);
				g_hookFailedEvent = CreateEvent(NULL, TRUE, FALSE, NULL);
				g_hooksInstalled.store(true, std::memory_order_release);
				if (MH_EnableHook(MH_ALL_HOOKS) != MH_OK) {
					log_to_file("ERROR: MH_EnableHook failed");
					// Some hooks may be live already and a thread inside one: off again, and that thread out, before
					// the trampolines go and this DLL is unmapped. Temporarily release our own worker inside-count so
					// DrainHookThreads can actually observe 0 active hook threads and verify thread RIPs.
					EnsurePatchesRestoredAndHooksDisabled();
					g_hookCalls.inside.fetch_sub(1, std::memory_order_acq_rel);
					const bool drained = DrainHookThreads(kDwmHookDetachDrainMs);
					g_hookCalls.inside.fetch_add(1, std::memory_order_acq_rel);
					CloseHandleOnce(&g_hookFailedEvent);
					CloseHandleOnce(&g_hostMonitorStopEvent);
					if (!drained) {
						log_to_file("WARNING: a thread of dwm.exe is still inside a hook that could not be enabled — staying loaded and inert");
						keepLoaded = true;
						return false;
					}
					HookUninitialize();
					return false;
				}
				LOG_ONLY_ONCE("DWM HOOK DLL INITIALIZATION. START LOGGING")

				// Create heartbeat event so host can detect hook is active. Its descriptor (shared/dwm_hook_security.h,
				// built on the stack): SYSTEM + the Window Manager group full (another session's dwm.exe creates the
				// same name), Administrators (the host) may open it and read its owner, nobody else anything. An event of
				// this name somebody else made first is not ours to signal "active" with: closed, and the host's
				// watchdog sees no hook (DwmHookOwnedEvent).
				{
					DwmHookSd sd;
					DwmHookObjectSd(sd, DwmHookObjectKind::EventDllOwns);
					g_heartbeatEvent = DwmHookOwnedEvent(sd.Attributes(), L"Global\\DesktopLUT_DwmHook_Active");
					if (g_heartbeatEvent)
						log_to_file("Heartbeat event created: Global\\DesktopLUT_DwmHook_Active");
					else
						log_to_file("WARNING: Failed to create heartbeat event");
					// Live FALD panel-file deliveries are taken (no re-injection for a panel-file change). Not fatal:
					// without it the host re-injects as before.
					g_faldPanelLiveEvent = DwmHookOwnedEvent(sd.Attributes(), DWM_HOOK_FALD_PANEL_LIVE_EVENT);
					if (!g_faldPanelLiveEvent)
						log_to_file("WARNING: FALD panel live-delivery event not created - panel file changes re-inject");
				}

				// Start the monitor thread: the host gone (an orphaned injection) and this hook unable to render both
				// end in a revert there. It blocks on the host's liveness mutex; the process-list poll is only its
				// fallback. Without a host pid it still serves the hook-failed report.
				{
					if (g_hostPid == 0)
						log_to_file("WARNING: No host.pid found — orphan detection disabled");
					if (g_hostMonitorStopEvent && g_hookFailedEvent) {
						// Counted as a thread inside the DLL before it exists (HostMonitorThreadFunc gives the count back).
						g_hookCalls.inside.fetch_add(1, std::memory_order_acq_rel);
						g_hostMonitorThread = CreateThread(NULL, 0, HostMonitorThreadFunc, NULL, 0, NULL);
						if (!g_hostMonitorThread) g_hookCalls.inside.fetch_sub(1, std::memory_order_acq_rel);
					}
					if (g_hostMonitorThread) {
						char buf[128];
						sprintf_s(buf, "Hook monitor started (host PID %lu, liveness mutex %s)", g_hostPid,
							g_hostPid == 0 ? "n/a" : g_hostAliveMutexOffered ? "offered" : "not offered: polling");
						log_to_file(buf);
					} else {
						log_to_file("WARNING: Failed to create the hook monitor thread");
						// Nobody would serve the hook-failed event: the present path then closes the heartbeat itself.
						CloseHandleOnce(&g_hookFailedEvent);
						if (HookRenderInitFailed()) {   // (reported in the instant before: do it here)
							CloseHandleOnce(&g_heartbeatEvent);
							CloseHandleOnce(&g_faldPanelLiveEvent);
						}
					}
				}

				// The unload thread, which serves the request event created at the top of the attach
				// (shared/dwm_hook_unload.h). Without the thread the event is closed: a host that cannot open it falls
				// back to FreeLibrary, and DLL_PROCESS_DETACH then does what it can.
				{
					g_unloadThreadStopEvent = CreateEvent(NULL, TRUE, FALSE, NULL);
					if (g_unloadThreadStopEvent && g_unloadRequestEvent) {
						g_hookCalls.inside.fetch_add(1, std::memory_order_acq_rel);   // counted before it exists
						g_unloadThread = CreateThread(NULL, 0, UnloadThreadFunc, NULL, 0, NULL);
						if (!g_unloadThread) g_hookCalls.inside.fetch_sub(1, std::memory_order_acq_rel);
					}
					if (g_unloadThread) {
						log_to_file("Unload thread started (the host asks by event; no FreeLibrary from outside)");
					} else {
						log_to_file("WARNING: no unload thread - the host falls back to FreeLibrary");
						CloseHandleOnce(&g_unloadRequestEvent);
					}
				}

				return true;
			}
			log_to_file("Hook condition not met — self-unloading");
			return false;
}

static DWORD WINAPI AttachWorkerThreadFunc(LPVOID)
{
	bool keepLoaded = false;
	const bool ok = AttachWorkerBody(keepLoaded);
	if (ok) {
		if (g_attachOkEvent) SetEvent(g_attachOkEvent);
		if (g_attachDoneEvent) SetEvent(g_attachDoneEvent);
		g_hookCalls.inside.fetch_sub(1, std::memory_order_acq_rel);
		return 0;
	}
	if (keepLoaded) {
		// Unsafe to unmap (a dwm.exe thread did not drain out of a partially enabled hook):
		// leave hooks disabled, keep DLL mapped & inert, and report failure (AttachOk stays unsignaled).
		CloseHandleOnce(&g_unloadRequestEvent);
		CloseHandleOnce(&g_unloadBusyEvent);
		if (g_attachDoneEvent) SetEvent(g_attachDoneEvent);
		g_hookCalls.inside.fetch_sub(1, std::memory_order_acq_rel);
		return 0;
	}
	// Failed to attach and safe to unload: tear down everything outside the loader lock BEFORE signaling
	// g_attachDoneEvent (with g_attachOkEvent left unsignaled) and self-unload cleanly.
	EnsurePatchesRestoredAndHooksDisabled();
	TeardownAfterDrain(false);
	g_unloadPrepared.store(true, std::memory_order_release);
	CloseHandleOnce(&g_unloadRequestEvent);
	CloseHandleOnce(&g_unloadBusyEvent);
	if (g_attachDoneEvent) SetEvent(g_attachDoneEvent);
	CloseHandleOnce(&g_attachDoneEvent);
	CloseHandleOnce(&g_attachOkEvent);
	g_hookCalls.inside.fetch_sub(1, std::memory_order_acq_rel);
	FreeLibraryAndExitThread(g_hModule, 0);
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD fdwReason, LPVOID lpReserved)
{
	switch (fdwReason)
	{
	case DLL_PROCESS_ATTACH:
		{
			// Minimal work under LdrpLoaderLock: init dirs, create synchronization events, and offload
			// AOB scanning, LUT/FALD staging, MinHook, and inline patching to AttachWorkerThreadFunc.
			g_hModule = hModule;
			// Force C locale so sscanf("%f") always uses '.' as decimal separator,
			// regardless of the system locale.
			setlocale(LC_NUMERIC, "C");
			DwmHookInitDirs(hModule);

			// Create unload & attach events with explicit DACLs (stack-built: zero heap allocation).
			{
				DwmHookSd busySd, reqSd, doneSd, okSd;
				wchar_t requestName[96], busyName[96], doneName[96], okName[96];
				const DWORD pid = GetCurrentProcessId();
				DwmHookUnloadRequestEventName(pid, requestName, _countof(requestName));
				DwmHookUnloadBusyEventName(pid, busyName, _countof(busyName));
				DwmHookAttachDoneEventName(pid, doneName, _countof(doneName));
				DwmHookAttachOkEventName(pid, okName, _countof(okName));
				if (DwmHookObjectSd(busySd, DwmHookObjectKind::EventDllOwnsHostSignals)) {
					g_unloadBusyEvent = CreateEventW(&busySd.sa, TRUE, FALSE, busyName);
					if (g_unloadBusyEvent && GetLastError() == ERROR_ALREADY_EXISTS && !DwmHookHandleOwnerTrusted(g_unloadBusyEvent)) {
						CloseHandle(g_unloadBusyEvent);
						g_unloadBusyEvent = NULL;
					}
				}
				if (DwmHookObjectSd(reqSd, DwmHookObjectKind::EventDllOwnsHostSignals)) {
					g_unloadRequestEvent = CreateEventW(&reqSd.sa, FALSE, FALSE, requestName);
					if (g_unloadRequestEvent && GetLastError() == ERROR_ALREADY_EXISTS && !DwmHookHandleOwnerTrusted(g_unloadRequestEvent)) {
						CloseHandle(g_unloadRequestEvent);
						g_unloadRequestEvent = NULL;
					}
				}
				if (DwmHookObjectSd(doneSd, DwmHookObjectKind::EventDllOwns)) {
					g_attachDoneEvent = CreateEventW(&doneSd.sa, TRUE, FALSE, doneName);
					if (g_attachDoneEvent) {
						if (GetLastError() == ERROR_ALREADY_EXISTS && !DwmHookHandleOwnerTrusted(g_attachDoneEvent)) {
							CloseHandle(g_attachDoneEvent);
							g_attachDoneEvent = NULL;
						} else {
							ResetEvent(g_attachDoneEvent);
						}
					}
				}
				if (DwmHookObjectSd(okSd, DwmHookObjectKind::EventDllOwns)) {
					g_attachOkEvent = CreateEventW(&okSd.sa, TRUE, FALSE, okName);
					if (g_attachOkEvent) {
						if (GetLastError() == ERROR_ALREADY_EXISTS && !DwmHookHandleOwnerTrusted(g_attachOkEvent)) {
							CloseHandle(g_attachOkEvent);
							g_attachOkEvent = NULL;
						} else {
							ResetEvent(g_attachOkEvent);
						}
					}
				}
			}

			g_hookCalls.inside.fetch_add(1, std::memory_order_acq_rel);
			g_attachWorkerThread = CreateThread(NULL, 0, AttachWorkerThreadFunc, NULL, 0, NULL);
			if (!g_attachWorkerThread) {
				g_hookCalls.inside.fetch_sub(1, std::memory_order_acq_rel);
				CloseHandleOnce(&g_attachOkEvent);
				CloseHandleOnce(&g_attachDoneEvent);
				CloseHandleOnce(&g_unloadRequestEvent);
				CloseHandleOnce(&g_unloadBusyEvent);
				return FALSE;
			}
			return TRUE;
		}
	case DLL_PROCESS_DETACH:
		// lpReserved != NULL => the process (dwm.exe) is terminating, not an explicit
		// FreeLibrary uninject. On process exit the OS reclaims all memory, handles, and
		// the patched code pages, so the blocking thread-join + D3D teardown + free() below
		// are not only unnecessary but actively dangerous under the loader lock (a deadlock
		// if the monitored thread is blocked needing the lock). Skip all cleanup; only do
		// the full teardown on a real FreeLibrary unload (lpReserved == NULL, the host
		// uninject path). Matches dwm_hook/CLAUDE.md: "never block under the loader lock".
		if (lpReserved != NULL) {
			break;
		}
		if (g_unloadPrepared.load(std::memory_order_acquire)) {
			// The normal way out: the unload or failed-attach thread saw every thread leave, tore
			// everything down outside the loader lock and called FreeLibraryAndExitThread.
			log_to_file("DLL_PROCESS_DETACH: unloaded cleanly outside loader lock");
			break;
		}
		// A plain FreeLibrary (a host from before the unload thread, or one that could not open its event). This
		// cannot refuse to unload, so it does what it can inside a short budget: hooks off, then the same wait for
		// the threads inside (shared/dwm_hook_unload.h; it used to free the trampolines and the D3D objects at once,
		// under a render thread that was still in RenderLUT: dwm.exe crashed in "DwmHook.dll_unloaded", 2026-11-15).
		log_to_file("DLL_PROCESS_DETACH: cleanup starting (plain FreeLibrary)");

		// The DLL's own threads: told to stop, then waited for with every other thread inside (they are counted in
		// g_hookCalls). Not a join on their handles: a thread that returns cannot END while this thread holds the
		// loader lock, so that join always ran into its timeout.
		if (g_hostMonitorStopEvent) {
			SetEvent(g_hostMonitorStopEvent);
		}
		if (g_unloadThreadStopEvent) {
			SetEvent(g_unloadThreadStopEvent);
		}

		// Close heartbeat event (host will see hook as gone)
		CloseHandleOnce(&g_heartbeatEvent);
		CloseHandleOnce(&g_faldPanelLiveEvent);

		// Wait for any concurrent revert to complete, or do it now.
		EnsurePatchesRestoredAndHooksDisabled();

		if (g_hooksInstalled.load(std::memory_order_acquire) || g_hookCalls.inside.load(std::memory_order_acquire) != 0) {
			char why[224] = "";
			if (!DrainHookThreads(kDwmHookDetachDrainMs, why, sizeof(why))) {
				char msg[352];
				sprintf_s(msg, "WARNING: this unload cannot wait any longer: %s", why);
				log_to_file(msg);
			}
		}
		TeardownAfterDrain(true);
		log_to_file("DLL_PROCESS_DETACH: cleanup complete");
		break;
	default:
		break;
	}
	return TRUE;
}
