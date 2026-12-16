#include "pch.h"
// DesktopLUT DWM Hook - hook_sdr_gamma.cpp
// Opt-in per-surface SDR 2.2 gamma in Windows HDR composition (CP4 Layer 3):
// intercepts ID3D11Device::CreatePixelShader and surgically rewrites Microsoft's
// inlined 15-instruction BoostSDRLuminance SM4/SM5 block inside dwmcore.dll's
// linked pixel shaders using the precompiled Gamma 2.2 template.
#include "hook_sdr_gamma.h"
#include "hook_sdr_gamma_bytecode.h"
#include "hook_render.h"
#include "hook_log.h"
#include "../shared/dwm_hook_dxbc.h"
#include "../shared/dwm_hook_config.h"
#include "../shared/dwm_hook_resolution.h"
#include "../shared/dwm_hook_security.h"
#include "../shared/dwm_hook_unload.h"

#include <dxgi.h>
#include <stdio.h>
#include <string.h>

// POD private-data GUID stamped on any ID3D11Device that has compiled a rewritten BoostSDRLuminance
// pixel shader (value = positive splice count 1..0x7FFFFFFF) or been observed as an already-rendering
// stock device in InitializeStuff (value = kSdrGammaTagStock = 0x80000000u). Uses SetPrivateData
// (POD copy, NEVER SetPrivateDataInterface) so zero DLL pointers survive unload.
extern const GUID kDlutSdrGamma22DeviceGuid =
	{ 0x8F4C2A19u, 0x6B3Du, 0x4E72u, { 0xA1u, 0x58u, 0x3Cu, 0x94u, 0xD7u, 0x0Eu, 0x62u, 0xB5u } };

// POD private-data GUID stamped on individual ID3D11PixelShader* objects in live-eviction mode:
//   1u = spliced (pure 2.2)
//   2u = stock (latched OFF)
//   3u = stock (rewrite failed while latched ON -> also increments rewriteFailures)
//   4u = spliced with mixed HDR + ACM SDR guard (SDRBoost > 1.001f)
// Always written via SetPrivateData (POD copy, NEVER SetPrivateDataInterface).
extern const GUID kDlutSdrGammaPsGuid =
	{ 0x4E7A91C3u, 0x2D58u, 0x4B16u, { 0x9Cu, 0x3Au, 0x71u, 0xE5u, 0x08u, 0xF4u, 0xB2u, 0x6Du } };

static constexpr uint32_t kSdrGammaTagStock = 0x80000000u;

static constexpr uint32_t kSdrPsTagSpliced     = 1u;
static constexpr uint32_t kSdrPsTagStock       = 2u;
static constexpr uint32_t kSdrPsTagFailed      = 3u;
static constexpr uint32_t kSdrPsTagSplicedAcm  = 4u;

static constexpr uint32_t kSdrSweepMaxDevices   = 64u;
static constexpr uint32_t kSdrSweepMaxListNodes = 65536u;
static constexpr uint32_t kSdrSweepMaxCollect   = 512u;

struct SdrLiveEvictConfig {
	CRITICAL_SECTION* dmCs;
	const uint8_t*    dmVec;
	const void*       psVtable;
	const void*       linkedVtable;
	const void*       linkedTableVtable;
	const void*       resMgrVtable;
	uint32_t          offDevLost;
	uint32_t          offDevResMgr;
	uint32_t          offResMgrList;
	uint32_t          offResMgrDev;
	uint32_t          offResMgrBackptr;
	uint32_t          offResNotifiers;
	uint32_t          offResListEntry;
	uint32_t          offResValid;
	uint32_t          offResD3dPs;
	uint32_t          offLinkedBlob;
	uint32_t          offTableInLinked;
};

struct SdrSweepCandidate {
	uint8_t* res;       // CD3DPixelShader*
	uint8_t* notifier;  // CDeviceResourceTable<CD3DPixelShader, CLinkedShader>*
	uint32_t psTag;     // 0=untagged, 1=spliced, 2=stock, 3=failed, 4=spliced-acm
};

struct SdrPhase1Result {
	bool              ok;
	uint32_t          devices;
	uint32_t          psTotal;
	uint32_t          boostClass;
	uint32_t          spliced;
	uint32_t          stock;
	uint32_t          untagged;
	uint32_t          count;
	SdrSweepCandidate items[kSdrSweepMaxCollect];
};

static DwmHookCallGate* g_sdrCallGate = NULL;
static std::atomic<bool>* g_sdrHooksInstalled = NULL;
static std::atomic<PFN_ID3D11Device_CreatePixelShader> g_createPsOrig{ NULL };
static std::atomic<PFN_ID3D11Device_CreatePixelShader> g_createPsTarget{ NULL };
static std::atomic<uint32_t> g_sdrSpliceCount{ 0u };
static std::atomic<bool> g_sdrHookArmed{ false };
static std::atomic<bool> g_sdrFallbackLogged{ false };
static std::atomic<bool> g_sdrRevertLogged{ false };
static std::atomic<bool> g_sawHardwareRenderDevice{ false };

// CP4 two-phase live eviction state
static SdrLiveEvictConfig g_liveCfg = {};
static std::atomic<uint32_t> g_sdrLiveCapability{ 0u };   // 0=passive, 2=full live eviction
static std::atomic<bool> g_sdrGammaLatched{ false };
static std::atomic<bool> g_sdrGammaLatchedAcmGuard{ false };
static std::atomic<bool> g_sdrAttachCensusPending{ false };
static std::atomic<bool> g_sdrPhase2Faulted{ false };
static std::atomic<bool> g_sdrSweepInProgress{ false };
static std::atomic<uint32_t> g_sdrRewriteFailures{ 0u };
static std::atomic<bool> g_sdrBusyLogged{ false };
static std::atomic<bool> g_sdrAbortSuppressed{ false };
static std::atomic<uint32_t> g_sdrAbortKey{ 0u };         // (want ? 1 : 0) | (wantAcm ? 2 : 0)
static std::atomic<uint64_t> g_sdrAbortRetryAt{ 0u };     // GetTickCount64() before which the aborted key is not retried
static constexpr uint64_t kSdrAbortRetryMs = 500u;

// DWM_HOOK_CAP_* of this injection (SetDwmHookAttachCaps): stamped into every published status and snapshot.
static std::atomic<uint32_t> g_hookAttachCaps{ 0u };

static SRWLOCK g_sdrStatusLock = SRWLOCK_INIT;
static DwmHookSdrGammaStatus g_sdrStatus = {
	DWM_HOOK_SDR_STATUS_MAGIC,
	DWM_HOOK_SDR_STATUS_VERSION,
	0u, 0u, 0u, 0u, 0u, DWM_HOOK_SDR_SWEEP_NO_CAP,
	0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u
};

// CFG-safe call into MinHook RWX trampoline (mirrors CallMinHookTrampoline in dllmain.cpp).
__declspec(noinline) __declspec(guard(nocf))
static HRESULT CallCreatePixelShaderTrampoline(
	PFN_ID3D11Device_CreatePixelShader fn,
	ID3D11Device* pThis,
	const void* pShaderBytecode,
	SIZE_T BytecodeLength,
	ID3D11ClassLinkage* pClassLinkage,
	ID3D11PixelShader** ppPixelShader)
{
	return fn(pThis, pShaderBytecode, BytecodeLength, pClassLinkage, ppPixelShader);
}

// No-destructor SEH helper: read PE image bounds [base, end) of an already-loaded module.
static bool TryGetModuleBounds(HMODULE hMod, uintptr_t* outBase, uintptr_t* outEnd)
{
	if (!hMod || !outBase || !outEnd) return false;
	*outBase = 0;
	*outEnd = 0;
	bool ok = false;
	__try {
		const uint8_t* base = (const uint8_t*)hMod;
		const IMAGE_DOS_HEADER* dos = (const IMAGE_DOS_HEADER*)base;
		if (dos->e_magic == IMAGE_DOS_SIGNATURE && dos->e_lfanew > 0 && dos->e_lfanew <= 0x100000) {
			const IMAGE_NT_HEADERS* nt = (const IMAGE_NT_HEADERS*)(base + dos->e_lfanew);
			if (nt->Signature == IMAGE_NT_SIGNATURE && nt->OptionalHeader.SizeOfImage >= 0x1000u) {
				const uintptr_t start = (uintptr_t)base;
				const uintptr_t end = start + (uintptr_t)nt->OptionalHeader.SizeOfImage;
				if (end > start) {
					*outBase = start;
					*outEnd = end;
					ok = true;
				}
			}
		}
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		ok = false;
	}
	return ok;
}

// No-destructor SEH helper: read ID3D11Device::CreatePixelShader (vtable slot 15).
static bool TryReadCreatePixelShaderSlot(ID3D11Device* dev, uintptr_t* outFn)
{
	if (!dev || !outFn) return false;
	*outFn = 0;
	bool ok = false;
	__try {
		void* const* vt = *(void* const* const*)dev;
		if (vt && vt[15]) {
			*outFn = (uintptr_t)vt[15];
			ok = true;
		}
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		ok = false;
	}
	return ok;
}

PFN_ID3D11Device_CreatePixelShader ResolveD3D11CreatePixelShader()
{
	HMODULE hD3d11 = GetModuleHandleW(L"d3d11.dll");
	if (!hD3d11) return NULL;

	uintptr_t d3d11Base = 0;
	uintptr_t d3d11End = 0;
	if (!TryGetModuleBounds(hD3d11, &d3d11Base, &d3d11End)) return NULL;

	PFN_D3D11_CREATE_DEVICE pfnCreate =
		(PFN_D3D11_CREATE_DEVICE)GetProcAddress(hD3d11, "D3D11CreateDevice");
	if (!pfnCreate) return NULL;

	ID3D11Device* tmpDev = NULL;
	ID3D11DeviceContext* tmpCtx = NULL;
	D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
	// Probe a multithreaded BGRA HARDWARE device first (matching DWM's actual render device and
	// avoiding loading d3d10warp.dll on systems with a normal hardware adapter); fall back to WARP
	// only if hardware creation fails (e.g. headless/remote/software sessions).
	HRESULT hr = pfnCreate(
		NULL, D3D_DRIVER_TYPE_HARDWARE, NULL,
		D3D11_CREATE_DEVICE_BGRA_SUPPORT,
		NULL, 0, D3D11_SDK_VERSION,
		&tmpDev, &fl, &tmpCtx);
	if (FAILED(hr) || !tmpDev) {
		if (tmpCtx) { tmpCtx->Release(); tmpCtx = NULL; }
		if (tmpDev) { tmpDev->Release(); tmpDev = NULL; }
		hr = pfnCreate(
			NULL, D3D_DRIVER_TYPE_WARP, NULL,
			D3D11_CREATE_DEVICE_SINGLETHREADED,
			NULL, 0, D3D11_SDK_VERSION,
			&tmpDev, &fl, &tmpCtx);
	}
	if (FAILED(hr) || !tmpDev) {
		if (tmpCtx) tmpCtx->Release();
		if (tmpDev) tmpDev->Release();
		return NULL;
	}

	uintptr_t fnAddr = 0;
	const bool gotSlot = TryReadCreatePixelShaderSlot(tmpDev, &fnAddr);
	if (tmpCtx) tmpCtx->Release();
	tmpDev->Release();

	if (!gotSlot || fnAddr < d3d11Base || fnAddr >= d3d11End) return NULL;
	return (PFN_ID3D11Device_CreatePixelShader)fnAddr;
}

void ConfigureSdrGammaHook(DwmHookCallGate* callGate, std::atomic<bool>* hooksInstalled)
{
	g_sdrCallGate = callGate;
	g_sdrHooksInstalled = hooksInstalled;
}

void SetCreatePixelShaderOriginal(PFN_ID3D11Device_CreatePixelShader orig)
{
	g_createPsOrig.store(orig, std::memory_order_release);
}

void SetCreatePixelShaderTarget(PFN_ID3D11Device_CreatePixelShader target)
{
	g_createPsTarget.store(target, std::memory_order_release);
}

PFN_ID3D11Device_CreatePixelShader GetCreatePixelShaderTarget()
{
	return g_createPsTarget.load(std::memory_order_acquire);
}

uint32_t GetSdrGammaSpliceCount()
{
	return g_sdrSpliceCount.load(std::memory_order_acquire);
}

void SetDwmHookAttachCaps(uint32_t caps)
{
	g_hookAttachCaps.store(caps, std::memory_order_release);
}

void SetSdrGammaHookArmed(bool armed)
{
	g_sdrHookArmed.store(armed, std::memory_order_release);
}

bool GetSdrGammaHookArmed()
{
	return g_sdrHookArmed.load(std::memory_order_acquire);
}

static inline bool IsSdrLiveEvictActive()
{
	return g_sdrLiveCapability.load(std::memory_order_acquire) == 2u &&
	       !g_sdrPhase2Faulted.load(std::memory_order_acquire);
}

uint32_t GetSdrGammaArmedFlags()
{
	uint32_t flags = 0u;
	if (g_sdrHookArmed.load(std::memory_order_acquire))
		flags |= DWM_HOOK_SDR_GAMMA_FLAG_ARMED;
	if (IsSdrLiveEvictActive())
		flags |= DWM_HOOK_SDR_GAMMA_FLAG_LIVE_AVAIL;
	if (g_sdrGammaLatched.load(std::memory_order_acquire)) {
		flags |= DWM_HOOK_SDR_GAMMA_FLAG_LATCHED;
		if (g_sdrGammaLatchedAcmGuard.load(std::memory_order_acquire))
			flags |= DWM_HOOK_SDR_GAMMA_FLAG_ACM_GUARD;
	}
	return flags;
}

bool GetSdrGammaLatched()
{
	return g_sdrGammaLatched.load(std::memory_order_acquire);
}

void ReadSdrGammaStatusSnapshot(DwmHookSdrGammaStatus* out)
{
	if (!out) return;
	DwmHookSdrGammaStatus snap = {};
	AcquireSRWLockShared(&g_sdrStatusLock);
	memcpy(&snap, &g_sdrStatus, sizeof(snap));
	ReleaseSRWLockShared(&g_sdrStatusLock);

	snap.magic = DWM_HOOK_SDR_STATUS_MAGIC;
	snap.version = DWM_HOOK_SDR_STATUS_VERSION;
	snap.seq = 0u;
	snap.capability = g_sdrPhase2Faulted.load(std::memory_order_acquire)
		? 0u : g_sdrLiveCapability.load(std::memory_order_acquire);
	const bool latched = g_sdrGammaLatched.load(std::memory_order_acquire);
	snap.latched = latched ? 1u : 0u;
	snap.acmGuarded = (latched && g_sdrGammaLatchedAcmGuard.load(std::memory_order_acquire)) ? 1u : 0u;
	snap.rewriteFailures = g_sdrRewriteFailures.load(std::memory_order_acquire);
	snap.hookCaps = g_hookAttachCaps.load(std::memory_order_acquire);
	memcpy(out, &snap, sizeof(snap));
}

static void PublishSdrGammaStatus(uint32_t lastResult, bool bumpSerial,
                                  const SdrPhase1Result* p1, uint32_t evicted, uint32_t sweepUs,
                                  int splicedOverride = -1)
{
	AcquireSRWLockExclusive(&g_sdrStatusLock);
	g_sdrStatus.magic = DWM_HOOK_SDR_STATUS_MAGIC;
	g_sdrStatus.version = DWM_HOOK_SDR_STATUS_VERSION;
	g_sdrStatus.capability = g_sdrPhase2Faulted.load(std::memory_order_acquire)
		? 0u : g_sdrLiveCapability.load(std::memory_order_acquire);
	const bool latched = g_sdrGammaLatched.load(std::memory_order_acquire);
	g_sdrStatus.latched = latched ? 1u : 0u;
	g_sdrStatus.acmGuarded = (latched && g_sdrGammaLatchedAcmGuard.load(std::memory_order_acquire)) ? 1u : 0u;
	if (bumpSerial) g_sdrStatus.serial++;
	g_sdrStatus.lastResult = lastResult;
	if (p1) {
		g_sdrStatus.devices = p1->devices;
		g_sdrStatus.psTotal = p1->psTotal;
		g_sdrStatus.boostClass = p1->boostClass;
		g_sdrStatus.spliced = (splicedOverride >= 0) ? (uint32_t)splicedOverride : p1->spliced;
		g_sdrStatus.stock = p1->stock;
		g_sdrStatus.untagged = p1->untagged;
	}
	g_sdrStatus.evicted = evicted;
	g_sdrStatus.rewriteFailures = g_sdrRewriteFailures.load(std::memory_order_acquire);
	g_sdrStatus.sweepUs = sweepUs;
	g_sdrStatus.hookCaps = g_hookAttachCaps.load(std::memory_order_acquire);
	ReleaseSRWLockExclusive(&g_sdrStatusLock);
}

// No-destructor SEH helper: stamp a POD uint32 tag on `dev` (never SetPrivateDataInterface!).
static bool TrySetDeviceSdrGammaTag(ID3D11Device* dev, uint32_t value)
{
	if (!dev) return false;
	bool ok = false;
	__try {
		ok = SUCCEEDED(dev->SetPrivateData(kDlutSdrGamma22DeviceGuid, sizeof(uint32_t), &value));
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		ok = false;
	}
	return ok;
}

// No-destructor SEH helper: read the POD uint32 tag from `dev` if present.
static bool TryGetDeviceSdrGammaTag(ID3D11Device* dev, uint32_t* outValue)
{
	if (!dev || !outValue) return false;
	*outValue = 0u;
	bool ok = false;
	__try {
		UINT sz = sizeof(uint32_t);
		uint32_t val = 0u;
		if (SUCCEEDED(dev->GetPrivateData(kDlutSdrGamma22DeviceGuid, &sz, &val)) &&
		    sz == sizeof(uint32_t)) {
			*outValue = val;
			ok = true;
		}
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		ok = false;
	}
	return ok;
}

// No-destructor SEH helper: stamp a POD uint32 tag on `ps` (never SetPrivateDataInterface!).
static bool TrySetPsSdrGammaTag(ID3D11PixelShader* ps, uint32_t value)
{
	if (!ps) return false;
	bool ok = false;
	__try {
		ok = SUCCEEDED(ps->SetPrivateData(kDlutSdrGammaPsGuid, sizeof(uint32_t), &value));
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		ok = false;
	}
	return ok;
}

static void SignalDwmSdrGammaEvent()
{
#ifndef DLUT_HOOK_TESTING
	wchar_t evName[96];
	DwmHookSdrGammaSplicedEventName((uint32_t)GetCurrentProcessId(), evName, _countof(evName));
	HANDLE h = OpenEventW(EVENT_MODIFY_STATE, FALSE, evName);
	if (h) {
		(void)SetEvent(h);
		CloseHandle(h);
		return;
	}
	if (GetLastError() != ERROR_FILE_NOT_FOUND) return;

	// Create the manual-reset, initially signaled dwm.exe-owned kernel event once per dwm.exe lifetime.
	// Intentionally keep only the single creator handle open so the event survives DLL unload and
	// DesktopLUT restarts without ever leaking handles across re-injections.
	DwmHookSd sd;
	if (!DwmHookObjectSd(sd, DwmHookObjectKind::EventDllOwns, NULL)) return;
	HANDLE hCreated = CreateEventW(sd.Attributes(), TRUE, TRUE, evName);
	if (!hCreated) return;
	if (GetLastError() == ERROR_ALREADY_EXISTS) {
		// Another thread raced us and holds the lifetime anchor handle: ensure signaled and close ours.
		(void)SetEvent(hCreated);
		CloseHandle(hCreated);
	}
#endif
}

static void ResetDwmSdrGammaEvent()
{
#ifndef DLUT_HOOK_TESTING
	wchar_t evName[96];
	DwmHookSdrGammaSplicedEventName((uint32_t)GetCurrentProcessId(), evName, _countof(evName));
	HANDLE h = OpenEventW(EVENT_MODIFY_STATE, FALSE, evName);
	if (h) {
		(void)ResetEvent(h);
		CloseHandle(h);
	}
#endif
}

#ifndef DLUT_HOOK_TESTING
static bool IsWarpDeviceSeh(ID3D11Device* dev)
{
	if (!dev) return false;
	bool isWarp = false;
	IDXGIDevice* dxgiDev = NULL;
	IDXGIAdapter* adapter = NULL;
	__try {
		if (SUCCEEDED(dev->QueryInterface(__uuidof(IDXGIDevice), (void**)&dxgiDev)) && dxgiDev) {
			if (SUCCEEDED(dxgiDev->GetAdapter(&adapter)) && adapter) {
				DXGI_ADAPTER_DESC desc = {};
				if (SUCCEEDED(adapter->GetDesc(&desc))) {
					// Microsoft Basic Render Driver (WARP): VendorId 0x1414, DeviceId 0x008C.
					isWarp = (desc.VendorId == 0x1414u && desc.DeviceId == 0x008Cu);
				}
			}
		}
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		isWarp = false;
	}
	if (adapter) adapter->Release();
	if (dxgiDev) dxgiDev->Release();
	return isWarp;
}
#endif

bool IsSdrGammaEventSignaledLocal()
{
#ifdef DLUT_HOOK_TESTING
	return g_sdrSpliceCount.load(std::memory_order_acquire) > 0u;
#else
	wchar_t evName[96];
	DwmHookSdrGammaSplicedEventName((uint32_t)GetCurrentProcessId(), evName, _countof(evName));
	HANDLE h = OpenEventW(SYNCHRONIZE, FALSE, evName);
	if (!h) return false;
	const bool sig = (WaitForSingleObject(h, 0) == WAIT_OBJECT_0);
	CloseHandle(h);
	return sig;
#endif
}

void SyncSdrGammaStateForDevice(ID3D11Device* dev)
{
	if (!dev) return;
#ifndef DLUT_HOOK_TESTING
	if (!IsWarpDeviceSeh(dev)) {
		g_sawHardwareRenderDevice.store(true, std::memory_order_release);
	}
#endif
	// In CP4 live-eviction mode, per-ID3D11PixelShader tags and SdrGammaPresentSweepIfNeeded own the
	// authoritative splice state and kernel marker — never stamp kSdrGammaTagStock or zero splice count here.
	if (IsSdrLiveEvictActive()) {
		return;
	}
	// After a Phase 2 fault the passive bookkeeping below knows nothing about the per-PS tags: it would stamp this
	// device stock and clear the splice count and the kernel marker while shaders spliced in live mode are still
	// bound. Leave both as they are; the next injection's attach census settles them.
	if (g_sdrPhase2Faulted.load(std::memory_order_acquire)) {
		return;
	}

	uint32_t tag = 0u;
	const bool hasTag = TryGetDeviceSdrGammaTag(dev, &tag);
	if (hasTag && tag > 0u && tag != kSdrGammaTagStock) {
		// This render device already compiled spliced BoostSDRLuminance shaders: restore count & event.
		uint32_t expected = 0u;
		(void)g_sdrSpliceCount.compare_exchange_strong(
			expected, tag, std::memory_order_acq_rel, std::memory_order_acquire);
		SignalDwmSdrGammaEvent();
	} else {
		// Already-rendering stock device (untagged or explicitly tagged stock):
		// 1. Stamp kSdrGammaTagStock so later lazy shader compilations on this existing device never
		//    half-splice it (M1); a fresh device created on Win+Ctrl+Shift+B arrives untagged and splices cleanly.
		// 2. Authoritatively clear any stale splice state/kernel event when DWM's actual render device
		//    is stock (H3/M2: handles same-PID device resets even when CreatePixelShader wasn't hooked).
		if (!hasTag || tag == 0u) {
			(void)TrySetDeviceSdrGammaTag(dev, kSdrGammaTagStock);
		}
		const uint32_t prev = g_sdrSpliceCount.exchange(0u, std::memory_order_acq_rel);
		ResetDwmSdrGammaEvent();
		if (prev > 0u && !g_sdrRevertLogged.exchange(true, std::memory_order_relaxed)) {
			log_to_file("SDR Gamma 2.2: render device is stock (untagged) — cleared splice state");
		}
	}
}

// ---------------------------------------------------------------------------
// CP4 Two-Phase Read-Only-Validate -> Notifier-Evict Live Eviction Engine
// ---------------------------------------------------------------------------

static inline bool RvaRangeOk(size_t imageSize, uint32_t rva, size_t need)
{
	return (size_t)rva < imageSize && need <= imageSize - (size_t)rva;
}

static inline bool PtrInModule(uintptr_t baseAddr, uintptr_t endAddr, const void* p, size_t need)
{
	const uintptr_t a = (uintptr_t)p;
	return a >= baseAddr && a < endAddr && need <= (size_t)(endAddr - a);
}

// No-destructor SEH helper: validate all CP4 RVAs, offsets, and live vtable slots inside [dwmcoreBase, dwmcoreEnd).
static bool ValidateLiveEvictConfigSeh(const unsigned char* dwmcoreBase, size_t dwmcoreSize,
                                       const DwmHookResolution* res, SdrLiveEvictConfig* outCfg)
{
	if (!dwmcoreBase || dwmcoreSize < 0x100u || !res || !outCfg) return false;
	if (!DwmHookResolutionHasCp4LiveEvict(*res)) return false;

	const uintptr_t baseAddr = (uintptr_t)dwmcoreBase;
	const uintptr_t endAddr = baseAddr + dwmcoreSize;
	if (endAddr <= baseAddr) return false;

	if (res->offDmCs >= 0x1000u || res->offDmVec >= 0x1000u ||
	    res->offDevD3d11 >= 0x4000u || res->offDevLost >= 0x4000u || res->offDevResMgr >= 0x4000u ||
	    res->offResMgrList >= 0x1000u || res->offResMgrDev >= 0x1000u ||
	    res->offResMgrBackptr >= 0x1000u || res->offResNotifiers >= 0x1000u ||
	    res->offResListEntry >= 0x1000u || res->offResValid >= 0x1000u || res->offResD3dPs >= 0x1000u ||
	    res->offLinkedBlob >= 0x1000u || res->offTableInLinked >= 0x1000u) {
		return false;
	}

	if (!RvaRangeOk(dwmcoreSize, res->deviceManagerRva, (size_t)res->offDmCs + sizeof(CRITICAL_SECTION)) ||
	    !RvaRangeOk(dwmcoreSize, res->deviceManagerRva, (size_t)res->offDmVec + 2u * sizeof(void*)) ||
	    !RvaRangeOk(dwmcoreSize, res->cd3dPixelShaderVtableRva, 4u * sizeof(void*)) ||
	    !RvaRangeOk(dwmcoreSize, res->linkedShaderVtableRva, sizeof(void*)) ||
	    !RvaRangeOk(dwmcoreSize, res->linkedShaderTableVtableRva, sizeof(void*)) ||
	    !RvaRangeOk(dwmcoreSize, res->resMgrVtableRva, sizeof(void*))) {
		return false;
	}
	if (res->resMgrDestroyResourceRva != 0u && !RvaRangeOk(dwmcoreSize, res->resMgrDestroyResourceRva, 1u)) {
		return false;
	}
	if (res->swapChainGetDeviceRva != 0u && !RvaRangeOk(dwmcoreSize, res->swapChainGetDeviceRva, 1u)) {
		return false;
	}

	bool ok = false;
	__try {
		void* const* psVt = (void* const*)(dwmcoreBase + res->cd3dPixelShaderVtableRva);
		void* const* linkedVt = (void* const*)(dwmcoreBase + res->linkedShaderVtableRva);
		void* const* tableVt = (void* const*)(dwmcoreBase + res->linkedShaderTableVtableRva);
		void* const* resMgrVt = (void* const*)(dwmcoreBase + res->resMgrVtableRva);

		// Verify CD3DPixelShader::vt[1/2/3] (AddRef / Release / IsValid) and other vtable anchors lie in dwmcore.
		if (PtrInModule(baseAddr, endAddr, psVt[1], 1u) &&
		    PtrInModule(baseAddr, endAddr, psVt[2], 1u) &&
		    PtrInModule(baseAddr, endAddr, psVt[3], 1u) &&
		    PtrInModule(baseAddr, endAddr, linkedVt[0], 1u) &&
		    PtrInModule(baseAddr, endAddr, resMgrVt[0], 1u) &&
		    PtrInModule(baseAddr, endAddr, tableVt[0], 5u)) {
			// Verify linkedShaderTableVtable[0] (`NotifyInvalidResource`) starts with E9 JMP into dwmcore (`ReleaseResource`).
			const uint8_t* notifyFn = (const uint8_t*)tableVt[0];
			if (notifyFn[0] == 0xE9u) {
				int32_t jmpRel = 0;
				memcpy(&jmpRel, notifyFn + 1, 4);
				const intptr_t target = (intptr_t)((uintptr_t)notifyFn + 5u) + (intptr_t)jmpRel;
				if ((uintptr_t)target >= baseAddr && (uintptr_t)target < endAddr) {
					outCfg->dmCs = (CRITICAL_SECTION*)(const_cast<unsigned char*>(dwmcoreBase) +
					                                   res->deviceManagerRva + res->offDmCs);
					outCfg->dmVec = dwmcoreBase + res->deviceManagerRva + res->offDmVec;
					outCfg->psVtable = (const void*)psVt;
					outCfg->linkedVtable = (const void*)linkedVt;
					outCfg->linkedTableVtable = (const void*)tableVt;
					outCfg->resMgrVtable = (const void*)resMgrVt;
					outCfg->offDevLost = res->offDevLost;
					outCfg->offDevResMgr = res->offDevResMgr;
					outCfg->offResMgrList = res->offResMgrList;
					outCfg->offResMgrDev = res->offResMgrDev;
					outCfg->offResMgrBackptr = res->offResMgrBackptr;
					outCfg->offResNotifiers = res->offResNotifiers;
					outCfg->offResListEntry = res->offResListEntry;
					outCfg->offResValid = res->offResValid;
					outCfg->offResD3dPs = res->offResD3dPs;
					outCfg->offLinkedBlob = res->offLinkedBlob;
					outCfg->offTableInLinked = res->offTableInLinked;
					ok = true;
				}
			}
		}
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		ok = false;
	}
	return ok;
}

void ConfigureSdrGammaLiveEvict(const unsigned char* dwmcoreBase, size_t dwmcoreSize, const DwmHookResolution& res)
{
	// Quiesce before updating g_liveCfg so Present sees either 0 or a fully initialized config.
	g_sdrLiveCapability.store(0u, std::memory_order_release);
	g_sdrAttachCensusPending.store(false, std::memory_order_release);
	g_sdrPhase2Faulted.store(false, std::memory_order_release);
	g_sdrAbortSuppressed.store(false, std::memory_order_release);
	g_sdrAbortRetryAt.store(0u, std::memory_order_release);
	g_sdrBusyLogged.store(false, std::memory_order_release);

	SdrLiveEvictConfig cfg = {};
	if (ValidateLiveEvictConfigSeh(dwmcoreBase, dwmcoreSize, &res, &cfg)) {
		g_liveCfg = cfg;
		g_sdrAttachCensusPending.store(true, std::memory_order_release);
		g_sdrLiveCapability.store(2u, std::memory_order_release);
		PublishSdrGammaStatus(DWM_HOOK_SDR_SWEEP_NONE, false, NULL, 0u, 0u);
		log_to_file("SDR Gamma 2.2: two-phase resource-list live eviction READY");
	} else {
		memset(&g_liveCfg, 0, sizeof(g_liveCfg));
		g_sdrLiveCapability.store(0u, std::memory_order_release);
		PublishSdrGammaStatus(DWM_HOOK_SDR_SWEEP_NO_CAP, false, NULL, 0u, 0u);
	}
}

void ResetSdrGammaLiveEvictState()
{
	g_sdrLiveCapability.store(0u, std::memory_order_release);
	g_sdrGammaLatched.store(false, std::memory_order_release);
	g_sdrGammaLatchedAcmGuard.store(false, std::memory_order_release);
	g_sdrAttachCensusPending.store(false, std::memory_order_release);
	g_sdrPhase2Faulted.store(false, std::memory_order_release);
	g_sdrSweepInProgress.store(false, std::memory_order_release);
	g_sdrRewriteFailures.store(0u, std::memory_order_release);
	g_sdrBusyLogged.store(false, std::memory_order_release);
	g_sdrAbortSuppressed.store(false, std::memory_order_release);
	g_sdrAbortKey.store(0u, std::memory_order_release);
	g_sdrAbortRetryAt.store(0u, std::memory_order_release);
	memset(&g_liveCfg, 0, sizeof(g_liveCfg));

	AcquireSRWLockExclusive(&g_sdrStatusLock);
	memset(&g_sdrStatus, 0, sizeof(g_sdrStatus));
	g_sdrStatus.magic = DWM_HOOK_SDR_STATUS_MAGIC;
	g_sdrStatus.version = DWM_HOOK_SDR_STATUS_VERSION;
	g_sdrStatus.lastResult = DWM_HOOK_SDR_SWEEP_NO_CAP;
	g_sdrStatus.hookCaps = g_hookAttachCaps.load(std::memory_order_acquire);
	ReleaseSRWLockExclusive(&g_sdrStatusLock);
}

// No-destructor SEH helpers for non-blocking CRITICAL_SECTION acquire/release on dwmcore!g_DeviceManager.
static bool TryEnterDmCsSeh(CRITICAL_SECTION* cs, bool* outEntered)
{
	if (!cs || !outEntered) return false;
	*outEntered = false;
	bool ok = false;
	__try {
		*outEntered = (TryEnterCriticalSection(cs) != FALSE);
		ok = true;
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		*outEntered = false;
		ok = false;
	}
	return ok;
}

static void LeaveDmCsSeh(CRITICAL_SECTION* cs)
{
	if (!cs) return;
	__try {
		LeaveCriticalSection(cs);
	} __except (EXCEPTION_EXECUTE_HANDLER) {
	}
}

// Phase 1 (Read-Only, SEH-guarded, zero C++ destructors, zero mutations):
// Walks g_DeviceManager -> live CD3DDevice -> CD3DResourceManager doubly-linked list -> CD3DPixelShader ->
// CDeviceResourceTable<CD3DPixelShader, CLinkedShader> -> CLinkedShader -> ID3DBlob, collecting all
// BoostSDRLuminance-class shaders and their POD PS tag. Aborts cleanly (ok=false) on ANY structural anomaly.
static bool SdrGammaPhase1ScanSeh(const SdrLiveEvictConfig* cfg, SdrPhase1Result* out)
{
	if (!cfg || !out) return false;
	memset(out, 0, sizeof(*out));

	bool ok = false;
	__try {
		const uint8_t* vecBegin = *(const uint8_t* const*)(cfg->dmVec);
		const uint8_t* vecEnd   = *(const uint8_t* const*)(cfg->dmVec + sizeof(void*));
		if (vecBegin == NULL && vecEnd == NULL) {
			out->ok = true;
			return true;
		}
		if (vecBegin == NULL || vecEnd == NULL || vecEnd < vecBegin) {
			return false;
		}
		const size_t span = (size_t)(vecEnd - vecBegin);
		if ((span % 0x10u) != 0u || (span / 0x10u) > kSdrSweepMaxDevices) {
			return false;
		}

		for (const uint8_t* slot = vecBegin; slot < vecEnd; slot += 0x10u) {
			uint8_t* dev = *(uint8_t* const*)slot;
			if (!dev) continue;
			// m_hrLost (4-byte HRESULT at offDevLost; 0 = healthy, non-zero = device lost).
			if (*(const uint32_t*)(dev + cfg->offDevLost) != 0u) continue;

			uint8_t* mgr = dev + cfg->offDevResMgr;
			if (*(void* const*)mgr != cfg->resMgrVtable) return false;
			if (*(void* const*)(mgr + cfg->offResMgrDev) != (void*)dev) return false;
			out->devices++;

			LIST_ENTRY* head = (LIST_ENTRY*)(mgr + cfg->offResMgrList);
			if (!head->Flink || !head->Blink || head->Flink->Blink != head || head->Blink->Flink != head)
				return false;

			LIST_ENTRY* le = head->Flink;
			uint32_t steps = 0u;
			while (le != head) {
				if (++steps > kSdrSweepMaxListNodes) return false;
				if (!le || !le->Flink || !le->Blink || le->Flink->Blink != le || le->Blink->Flink != le)
					return false;

				uint8_t* res = (uint8_t*)le - cfg->offResListEntry;
				if (*(void* const*)res != cfg->psVtable) {
					le = le->Flink;
					continue;
				}

				void* const back = *(void* const*)(res + cfg->offResMgrBackptr);
				if (back == NULL) {
					// Released (its manager already cleared the back pointer), awaiting the AdvanceFrame drain.
					le = le->Flink;
					continue;
				}
				if (back != (void*)mgr) return false;
				const uint8_t validByte = *(const uint8_t*)(res + cfg->offResValid);
				if (validByte > 1u) return false;
				if (validByte == 0u) {
					le = le->Flink;
					continue;
				}

				ID3D11PixelShader* ps = *(ID3D11PixelShader* const*)(res + cfg->offResD3dPs);
				if (!ps || *(void* const*)ps == NULL) return false;
				out->psTotal++;

				uint8_t* const* nBeg = *(uint8_t* const* const*)(res + cfg->offResNotifiers);
				uint8_t* const* nEnd = *(uint8_t* const* const*)(res + cfg->offResNotifiers + sizeof(void*));
				if (nEnd < nBeg) return false;
				const size_t nBytes = (size_t)((const uint8_t*)nEnd - (const uint8_t*)nBeg);
				if ((nBytes % sizeof(void*)) != 0u) return false;
				const size_t nCount = nBytes / sizeof(void*);
				if (nCount > 64u) return false;

				if (nCount == 0u) {
					le = le->Flink;
					continue;
				}
				if (nCount > 1u) {
					// If any notifier is a CLinkedShader table when nCount > 1, abort (violates 1-notifier invariant).
					for (size_t ni = 0u; ni < nCount; ni++) {
						uint8_t* candN = nBeg[ni];
						if (!candN) return false;
						if (*(void* const*)candN == cfg->linkedTableVtable) return false;
					}
					le = le->Flink;
					continue;
				}

				uint8_t* n = nBeg[0];
				if (!n) return false;
				if (*(void* const*)n != cfg->linkedTableVtable) {
					// Non-CLinkedShader pixel shader resource: skip safely.
					le = le->Flink;
					continue;
				}

				uint8_t* owner = *(uint8_t* const*)(n + 8u);
				if (owner != (n - cfg->offTableInLinked)) return false;
				if (*(void* const*)owner != cfg->linkedVtable) return false;

				ID3DBlob* blob = *(ID3DBlob* const*)(owner + cfg->offLinkedBlob);
				if (!blob || *(void* const*)blob == NULL) return false;
				const void* blobPtr = blob->GetBufferPointer();
				const SIZE_T blobSz = blob->GetBufferSize();
				if (!blobPtr || blobSz < 32u || blobSz > dwm_dxbc::kBoostSdrMaxPsBytes) return false;
				const uint8_t* blobBytes = (const uint8_t*)blobPtr;
				if (blobBytes[0] != 'D' || blobBytes[1] != 'X' || blobBytes[2] != 'B' || blobBytes[3] != 'C')
					return false;

				if (dwm_dxbc::HasMsBoostSdrPsBlock(blobBytes, (size_t)blobSz)) {
					out->boostClass++;
					UINT tagSz = sizeof(uint32_t);
					uint32_t psTag = 0u;
					if (FAILED(ps->GetPrivateData(kDlutSdrGammaPsGuid, &tagSz, &psTag)) || tagSz != sizeof(uint32_t)) {
						psTag = 0u;
					}
					if (psTag == kSdrPsTagSpliced || psTag == kSdrPsTagSplicedAcm) {
						out->spliced++;
					} else if (psTag == kSdrPsTagStock || psTag == kSdrPsTagFailed) {
						out->stock++;
					} else {
						out->untagged++;
					}
					if (out->count >= kSdrSweepMaxCollect) return false;
					out->items[out->count].res = res;
					out->items[out->count].notifier = n;
					out->items[out->count].psTag = psTag;
					out->count++;
				}

				le = le->Flink;
			}
		}
		ok = true;
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		ok = false;
	}
	out->ok = ok;
	return ok;
}

typedef ULONG (STDMETHODCALLTYPE *PFN_DwmResRefOp)(void* pThis);
typedef void  (STDMETHODCALLTYPE *PFN_DwmNotifyInvalidRes)(void* pNotifier, void* pResource);

// Phase 2 (Same Present, holding g_DeviceManager CS, SEH-guarded, zero C++ destructors):
// Invokes AddRef -> NotifyInvalidResource (ReleaseResource) -> Release on each collected shader that does
// not match the desired mode. Uses normal CFG-checked indirect calls into verified dwmcore.dll vtables.
static bool SdrGammaPhase2EvictSeh(const SdrLiveEvictConfig* cfg, const SdrPhase1Result* p1,
                                   bool want, uint32_t targetTag, uint32_t* outEvicted,
                                   uint32_t* outRemainingSpliced)
{
	if (!cfg || !p1 || !outEvicted || !outRemainingSpliced) return false;
	*outEvicted = 0u;
	*outRemainingSpliced = 0u;
	bool ok = false;
	uint32_t evicted = 0u;
	uint32_t remainingSpliced = 0u;
	__try {
		for (uint32_t i = 0u; i < p1->count; i++) {
			const uint32_t psTag = p1->items[i].psTag;
			const bool isSplicedTag = (psTag == kSdrPsTagSpliced || psTag == kSdrPsTagSplicedAcm);
			const bool shouldEvict = want
				? (psTag != targetTag)
				: isSplicedTag;
			if (!shouldEvict) {
				if (isSplicedTag) remainingSpliced++;
				continue;
			}

			uint8_t* res = p1->items[i].res;
			uint8_t* n   = p1->items[i].notifier;
			if (!res || !n ||
			    *(void* const*)res != cfg->psVtable || *(void* const*)n != cfg->linkedTableVtable) {
				if (isSplicedTag) remainingSpliced++;
				continue;
			}

			void* const* psVt = *(void* const* const*)res;
			void* const* nVt  = *(void* const* const*)n;
			PFN_DwmResRefOp pAddRef = (PFN_DwmResRefOp)psVt[1];
			PFN_DwmResRefOp pRelease = (PFN_DwmResRefOp)psVt[2];
			PFN_DwmNotifyInvalidRes pNotify = (PFN_DwmNotifyInvalidRes)nVt[0];
			pAddRef(res);
			pNotify(n, res);
			pRelease(res);
			evicted++;
		}
		ok = true;
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		ok = false;
	}
	*outEvicted = evicted;
	*outRemainingSpliced = remainingSpliced;
	return ok;
}

static uint32_t ElapsedMicros(LARGE_INTEGER start, LARGE_INTEGER freq)
{
	if (freq.QuadPart <= 0) return 0u;
	LARGE_INTEGER now = {};
	QueryPerformanceCounter(&now);
	if (now.QuadPart <= start.QuadPart) return 0u;
	const uint64_t us = (uint64_t)((now.QuadPart - start.QuadPart) * 1000000ll / freq.QuadPart);
	return (us > 0xFFFFFFFFull) ? 0xFFFFFFFFu : (uint32_t)us;
}

static inline uint32_t SdrSweepKey(bool want, bool wantAcm)
{
	return (want ? 1u : 0u) | (wantAcm ? 2u : 0u);
}

// A sweep aborted with zero mutations: hold the same request back for kSdrAbortRetryMs, then let a later present try
// again (dwmcore's lists are in a passing state now and then). A pending attach census stays pending: it is still owed.
// True when this abort is news for the log: the first one of this request, not one of its retries.
static bool NoteSdrSweepAborted(uint32_t key)
{
	const bool repeated = g_sdrAbortSuppressed.load(std::memory_order_acquire) &&
	                      g_sdrAbortKey.load(std::memory_order_acquire) == key;
	g_sdrAbortKey.store(key, std::memory_order_release);
	g_sdrAbortRetryAt.store(GetTickCount64() + kSdrAbortRetryMs, std::memory_order_release);
	g_sdrAbortSuppressed.store(true, std::memory_order_release);
	return !repeated;
}

__declspec(noinline)
static void SdrGammaRunSweepSlow(bool want, bool wantAcm)
{
	if (g_sdrSweepInProgress.exchange(true, std::memory_order_acq_rel)) {
		return;
	}
	struct SweepGuard {
		~SweepGuard() { g_sdrSweepInProgress.store(false, std::memory_order_release); }
	} guard;

	LARGE_INTEGER qpcFreq = {}, qpcStart = {};
	QueryPerformanceFrequency(&qpcFreq);
	QueryPerformanceCounter(&qpcStart);

	const SdrLiveEvictConfig cfg = g_liveCfg;
	const uint32_t key = SdrSweepKey(want, wantAcm);

	// The lock first: a sweep that does not get it, or that aborts, has spliced nothing and leaves the kernel marker
	// event alone. The marker is only touched after LeaveDmCsSeh, never under dwmcore's lock (OpenEventW / CreateEventW
	// / SetEvent are kernel calls), and only for what this sweep did.
	bool enteredCs = false;
	if (!TryEnterDmCsSeh(cfg.dmCs, &enteredCs)) {
		const bool news = NoteSdrSweepAborted(key);
		PublishSdrGammaStatus(DWM_HOOK_SDR_SWEEP_ABORT_PHASE1, true, NULL, 0u, ElapsedMicros(qpcStart, qpcFreq));
		if (news) log_to_file("SDR Gamma 2.2 sweep: ABORT_PHASE1 (g_DeviceManager CS fault) — retrying every 500 ms");
		return;
	}
	if (!enteredCs) {
		// Contended: leave pending so next Present retries without blocking DWM's render path.
		PublishSdrGammaStatus(DWM_HOOK_SDR_SWEEP_BUSY, false, NULL, 0u, ElapsedMicros(qpcStart, qpcFreq));
		if (!g_sdrBusyLogged.exchange(true, std::memory_order_relaxed)) {
			log_to_file("SDR Gamma 2.2 sweep: g_DeviceManager CS busy — will retry next Present");
		}
		return;
	}

	SdrPhase1Result p1;
	if (!SdrGammaPhase1ScanSeh(&cfg, &p1)) {
		LeaveDmCsSeh(cfg.dmCs);
		const bool news = NoteSdrSweepAborted(key);
		const uint32_t us = ElapsedMicros(qpcStart, qpcFreq);
		PublishSdrGammaStatus(DWM_HOOK_SDR_SWEEP_ABORT_PHASE1, true, &p1, 0u, us);
		if (news) {
			char msg[224];
			snprintf(msg, sizeof(msg),
				"SDR Gamma 2.2 sweep: ABORT_PHASE1 (zero mutations; devices=%u ps=%u boost=%u in %u us) — retrying every 500 ms",
				(unsigned)p1.devices, (unsigned)p1.psTotal, (unsigned)p1.boostClass, (unsigned)us);
			log_to_file(msg);
		}
		return;
	}

	const bool prevLatched = g_sdrGammaLatched.load(std::memory_order_acquire);
	const bool prevAcm = g_sdrGammaLatchedAcmGuard.load(std::memory_order_acquire);
	// A fresh ON sweep re-creates every Boost shader: the failures count starts over, before the latch lets one in.
	if (want) g_sdrRewriteFailures.store(0u, std::memory_order_release);
	g_sdrGammaLatched.store(want, std::memory_order_release);
	g_sdrGammaLatchedAcmGuard.store(wantAcm, std::memory_order_release);

	const uint32_t targetTag = want ? (wantAcm ? kSdrPsTagSplicedAcm : kSdrPsTagSpliced) : kSdrPsTagStock;
	uint32_t evicted = 0u;
	uint32_t remainingSpliced = 0u;
	const bool p2Ok = SdrGammaPhase2EvictSeh(&cfg, &p1, want, targetTag, &evicted, &remainingSpliced);
	LeaveDmCsSeh(cfg.dmCs);

	g_sdrAttachCensusPending.store(false, std::memory_order_release);
	g_sdrBusyLogged.store(false, std::memory_order_release);
	g_sdrAbortSuppressed.store(false, std::memory_order_release);
	g_sdrAbortRetryAt.store(0u, std::memory_order_release);

	const uint32_t us = ElapsedMicros(qpcStart, qpcFreq);
	if (!p2Ok) {
		if (evicted == 0u) {
			g_sdrGammaLatched.store(prevLatched, std::memory_order_release);
			g_sdrGammaLatchedAcmGuard.store(prevAcm, std::memory_order_release);
		}
		g_sdrPhase2Faulted.store(true, std::memory_order_release);
		PublishSdrGammaStatus(DWM_HOOK_SDR_SWEEP_FAULT_PHASE2, true, &p1, evicted, us);
		char msg[192];
		snprintf(msg, sizeof(msg),
			"SDR Gamma 2.2 sweep: FAULT_PHASE2 after %u evictions — halting further sweeps (%u us)",
			(unsigned)evicted, (unsigned)us);
		log_to_file(msg);
		return;
	}

	if (!want) {
		g_sdrSpliceCount.store(remainingSpliced, std::memory_order_release);
		if (remainingSpliced == 0u) {
			ResetDwmSdrGammaEvent();
		}
	} else {
		if (remainingSpliced > 0u) {
			uint32_t cur = g_sdrSpliceCount.load(std::memory_order_acquire);
			while (cur < remainingSpliced &&
			       !g_sdrSpliceCount.compare_exchange_weak(
			           cur, remainingSpliced, std::memory_order_acq_rel, std::memory_order_acquire)) {
			}
		}
		// Spliced shaders are live, or DWM re-creates the evicted ones spliced from its next draw on. With neither (an
		// SDR-only desktop holds no Boost shader) the detour signals with the first shader it splices.
		if (evicted > 0u || remainingSpliced > 0u) {
			SignalDwmSdrGammaEvent();
		}
	}

	// H1: Publish post-eviction remainingSpliced so DisengageCp4LiveSync / PlanCp4LiveStep see spliced==0 immediately!
	PublishSdrGammaStatus(DWM_HOOK_SDR_SWEEP_OK, true, &p1, evicted, us, (int)remainingSpliced);

	char msg[256];
	snprintf(msg, sizeof(msg),
		"SDR Gamma 2.2 sweep: want=%u acmGuard=%u devices=%u ps=%u boost=%u evicted=%u (preSpliced=%u remSpliced=%u stock=%u untagged=%u) in %u us",
		want ? 1u : 0u, wantAcm ? 1u : 0u,
		(unsigned)p1.devices, (unsigned)p1.psTotal, (unsigned)p1.boostClass, (unsigned)evicted,
		(unsigned)p1.spliced, (unsigned)remainingSpliced, (unsigned)p1.stock, (unsigned)p1.untagged, (unsigned)us);
	log_to_file(msg);
}

void SdrGammaPresentSweepIfNeeded()
{
	// Fast path (< 10 ns, zero stack probe): idle when live eviction is off, faulted, or latch matches want.
	if (g_sdrLiveCapability.load(std::memory_order_acquire) != 2u ||
	    g_sdrPhase2Faulted.load(std::memory_order_acquire) ||
	    !g_sdrHooksInstalled ||
	    !g_sdrHooksInstalled->load(std::memory_order_acquire)) {
		return;
	}

	const uint32_t flags = g_sharedGlobalFlags.load(std::memory_order_acquire);
	// Never evict toward ON if CreatePixelShader detour is not armed (e.g. NoteCreatePixelShaderSlotOnce
	// detected a wrapped/foreign vtable slot 15); reverting toward OFF remains allowed.
	const bool armed = g_sdrHookArmed.load(std::memory_order_acquire);
	const bool want = armed && ((flags & DWM_HOOK_GLOBAL_SDR_GAMMA22_HOOK) != 0u);
	const bool wantAcm = want && ((flags & DWM_HOOK_GLOBAL_SDR_GAMMA22_ACM_GUARD) != 0u);

	const bool curLatched = g_sdrGammaLatched.load(std::memory_order_acquire);
	const bool curAcm = g_sdrGammaLatchedAcmGuard.load(std::memory_order_acquire);
	const bool attachPending = g_sdrAttachCensusPending.load(std::memory_order_acquire);
	if (want == curLatched && wantAcm == curAcm && !attachPending) {
		// Nothing owed: an aborted request was withdrawn. The same request later is a new one (no wait, its own log line).
		if (g_sdrAbortSuppressed.load(std::memory_order_relaxed)) {
			g_sdrAbortSuppressed.store(false, std::memory_order_release);
		}
		return;
	}

	// The last attempt at exactly this aborted: not again before its retry time (the attach census waits like the rest).
	if (g_sdrAbortSuppressed.load(std::memory_order_acquire) &&
	    g_sdrAbortKey.load(std::memory_order_acquire) == SdrSweepKey(want, wantAcm) &&
	    GetTickCount64() < g_sdrAbortRetryAt.load(std::memory_order_acquire)) {
		return;
	}

	SdrGammaRunSweepSlow(want, wantAcm);
}

// No-destructor SEH helper: inspects `src` and splices the BoostSDRLuminance LIBF chunk into a fresh HeapAlloc buffer.
// Retained for existing LIBF parity tests.
bool SpliceBoostSdrGamma22Heap(const void* src, size_t srcLen, void** outBuf, size_t* outLen)
{
	if (!src || srcLen < 36u || !outBuf || !outLen) return false;
	*outBuf = NULL;
	*outLen = 0;

	void* alloc = NULL;
	size_t needed = 0;
	bool ok = false;
	__try {
		do {
			const uint8_t* bytes = (const uint8_t*)src;
			if (bytes[0] != 'D' || bytes[1] != 'X' || bytes[2] != 'B' || bytes[3] != 'C')
				break;
			const int idx = dwm_dxbc::FindTargetLibfChunkIndex(
				bytes, srcLen, "BoostSDRLuminance", "ColorConversionConstants", true);
			if (idx < 0) break;

			if (!dwm_dxbc::SpliceLibfChunkIntoBuffer(
					bytes, srcLen, idx,
					g_boostSdrGamma22LibfBytecode, sizeof(g_boostSdrGamma22LibfBytecode),
					NULL, 0, &needed) || needed == 0u) {
				break;
			}
			alloc = HeapAlloc(GetProcessHeap(), 0, needed);
			if (!alloc) break;
			ok = dwm_dxbc::SpliceLibfChunkIntoBuffer(
				bytes, srcLen, idx,
				g_boostSdrGamma22LibfBytecode, sizeof(g_boostSdrGamma22LibfBytecode),
				(uint8_t*)alloc, needed, &needed);
		} while (false);
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		ok = false;
	}
	if (!ok) {
		if (alloc) HeapFree(GetProcessHeap(), 0, alloc);
		return false;
	}
	*outBuf = alloc;
	*outLen = needed;
	return true;
}

// No-destructor SEH helper: inspects linked SM4/SM5 pixel shader `src` and rewrites every matched
// Microsoft BoostSDRLuminance block into a fresh HeapAlloc buffer (caller frees via HeapFree),
// selecting either the pure 2.2 template (`acmGuard=false`) or the mixed HDR+ACM SDR guard template (`acmGuard=true`).
bool RewriteBoostSdrPsHeapEx(const void* src, size_t srcLen, bool acmGuard,
                             void** outBuf, size_t* outLen, uint32_t* outMatchCount)
{
	if (outBuf) *outBuf = NULL;
	if (outLen) *outLen = 0u;
	if (outMatchCount) *outMatchCount = 0u;
	if (!src || srcLen < 64u || !outBuf || !outLen) return false;

	const uint8_t* const tmplBytes = acmGuard
		? g_boostSdrGamma22HdrOnlyLibfBytecode
		: g_boostSdrGamma22LibfBytecode;
	const size_t tmplSize = acmGuard
		? sizeof(g_boostSdrGamma22HdrOnlyLibfBytecode)
		: sizeof(g_boostSdrGamma22LibfBytecode);

	void* alloc = NULL;
	size_t needed = 0u;
	uint32_t matches = 0u;
	bool ok = false;
	__try {
		do {
			const uint8_t* bytes = (const uint8_t*)src;
			if (bytes[0] != 'D' || bytes[1] != 'X' || bytes[2] != 'B' || bytes[3] != 'C')
				break;
			if (!dwm_dxbc::MayContainMsBoostSdrPs(bytes, srcLen))
				break;
			if (!dwm_dxbc::RewriteLinkedBoostSdrPsIntoBuffer(
					bytes, srcLen,
					tmplBytes, tmplSize,
					NULL, 0u, &needed, &matches) || needed == 0u || matches == 0u) {
				break;
			}
			alloc = HeapAlloc(GetProcessHeap(), 0, needed);
			if (!alloc) break;
			ok = dwm_dxbc::RewriteLinkedBoostSdrPsIntoBuffer(
				bytes, srcLen,
				tmplBytes, tmplSize,
				(uint8_t*)alloc, needed, &needed, &matches);
		} while (false);
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		ok = false;
	}
	if (!ok) {
		if (alloc) HeapFree(GetProcessHeap(), 0, alloc);
		return false;
	}
	*outBuf = alloc;
	*outLen = needed;
	if (outMatchCount) *outMatchCount = matches;
	return true;
}

bool RewriteBoostSdrPsHeap(const void* src, size_t srcLen, void** outBuf, size_t* outLen, uint32_t* outMatchCount)
{
	return RewriteBoostSdrPsHeapEx(src, srcLen, false, outBuf, outLen, outMatchCount);
}

// No-destructor SEH helper: fast-filtered exact check for an unmodified Microsoft BoostSDRLuminance PS.
static bool ContainsMsBoostSdrQuick(const void* src, size_t srcLen)
{
	if (!src || srcLen < 64u) return false;
	bool found = false;
	__try {
		const uint8_t* bytes = (const uint8_t*)src;
		if (bytes[0] == 'D' && bytes[1] == 'X' && bytes[2] == 'B' && bytes[3] == 'C') {
			found = dwm_dxbc::HasMsBoostSdrPsBlock(bytes, srcLen);
		}
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		found = false;
	}
	return found;
}

#ifdef DLUT_HOOK_TESTING
void ResetSdrGammaHookTestState()
{
	g_sdrSpliceCount.store(0u, std::memory_order_release);
	g_sdrHookArmed.store(false, std::memory_order_release);
	g_sdrFallbackLogged.store(false, std::memory_order_release);
	g_sdrRevertLogged.store(false, std::memory_order_release);
	g_sawHardwareRenderDevice.store(false, std::memory_order_release);
	g_createPsOrig.store(NULL, std::memory_order_release);
	g_createPsTarget.store(NULL, std::memory_order_release);
	g_hookAttachCaps.store(0u, std::memory_order_release);
	ResetSdrGammaLiveEvictState();
}
#endif

HRESULT STDMETHODCALLTYPE ID3D11Device_CreatePixelShader_Detour(
	ID3D11Device* pThis,
	const void* pShaderBytecode,
	SIZE_T BytecodeLength,
	ID3D11ClassLinkage* pClassLinkage,
	ID3D11PixelShader** ppPixelShader)
{
	// First statement: capture the call gate locally so entry/exit always pair (no __try/__except here).
	DwmHookCallGate* const gate = g_sdrCallGate;
	if (gate) gate->inside.fetch_add(1, std::memory_order_acq_rel);
	struct LeaveGate {
		DwmHookCallGate* g;
		~LeaveGate() { if (g) g->inside.fetch_sub(1, std::memory_order_acq_rel); }
	} leaveGate{ gate };

	PFN_ID3D11Device_CreatePixelShader orig = g_createPsOrig.load(std::memory_order_acquire);
	if (!orig) return E_FAIL;

	const bool hooksReady = g_sdrHooksInstalled &&
	                        g_sdrHooksInstalled->load(std::memory_order_acquire);

	// -------------------------------------------------------------------------
	// CP4 Live Eviction Mode (g_sdrLiveCapability == 2 && !g_sdrPhase2Faulted):
	// Driven strictly by the render-thread latch (`g_sdrGammaLatched` / `g_sdrGammaLatchedAcmGuard`).
	// Stamps per-ID3D11PixelShader POD tags (kDlutSdrGammaPsGuid: 1=spliced, 2=stock, 3=failed, 4=spliced-acm)
	// and never blocks on passive kSdrGammaTagStock.
	// -------------------------------------------------------------------------
	if (IsSdrLiveEvictActive()) {
		const bool active = hooksReady && g_sdrGammaLatched.load(std::memory_order_acquire);
		const bool acmGuard = g_sdrGammaLatchedAcmGuard.load(std::memory_order_acquire);

		if (pClassLinkage == NULL && pShaderBytecode && BytecodeLength >= 64u) {
			if (active) {
				void* rewritten = NULL;
				size_t rewrittenLen = 0u;
				uint32_t matchCount = 0u;
				if (RewriteBoostSdrPsHeapEx(pShaderBytecode, (size_t)BytecodeLength, acmGuard,
				                            &rewritten, &rewrittenLen, &matchCount)) {
					const HRESULT hr = CallCreatePixelShaderTrampoline(
						orig, pThis, rewritten, rewrittenLen, pClassLinkage, ppPixelShader);
					HeapFree(GetProcessHeap(), 0, rewritten);
					rewritten = NULL;
					if (SUCCEEDED(hr)) {
						if (ppPixelShader && *ppPixelShader) {
							(void)TrySetPsSdrGammaTag(*ppPixelShader, acmGuard ? kSdrPsTagSplicedAcm : kSdrPsTagSpliced);
							const uint32_t cnt = g_sdrSpliceCount.fetch_add(1u, std::memory_order_acq_rel) + 1u;
							SignalDwmSdrGammaEvent();
							if (cnt == 1u) {
								g_sdrRevertLogged.store(false, std::memory_order_relaxed);
								char msg[208];
								snprintf(msg, sizeof(msg),
									"SDR Gamma 2.2: rewrote linked BoostSDRLuminance PS (%zu -> %zu bytes, %u block%s, acmGuard=%u)",
									(size_t)BytecodeLength, rewrittenLen, (unsigned)matchCount,
									matchCount == 1u ? "" : "s", acmGuard ? 1u : 0u);
								log_to_file(msg);
							}
						}
						return hr;
					}
					// Fail open: trampoline rejected rewritten PS -> create original, stamp tag 3u, record the failure.
					if (!g_sdrFallbackLogged.exchange(true, std::memory_order_relaxed)) {
						char msg[160];
						snprintf(msg, sizeof(msg),
							"SDR Gamma 2.2: CreatePixelShader rejected rewritten PS (0x%08lX, %zu -> %zu bytes) — falling back to original",
							(unsigned long)hr, (size_t)BytecodeLength, rewrittenLen);
						log_to_file(msg);
					}
					const HRESULT origHr = CallCreatePixelShaderTrampoline(
						orig, pThis, pShaderBytecode, BytecodeLength, pClassLinkage, ppPixelShader);
					if (SUCCEEDED(origHr) && ppPixelShader && *ppPixelShader) {
						// Counted only when the original works: if that is refused too (a removed device refuses
						// everything), the refusal says nothing about the rewrite.
						(void)TrySetPsSdrGammaTag(*ppPixelShader, kSdrPsTagFailed);
						g_sdrRewriteFailures.fetch_add(1u, std::memory_order_acq_rel);
					}
					return origHr;
				}
				const HRESULT origHr = CallCreatePixelShaderTrampoline(
					orig, pThis, pShaderBytecode, BytecodeLength, pClassLinkage, ppPixelShader);
				if (SUCCEEDED(origHr) && ppPixelShader && *ppPixelShader &&
				    ContainsMsBoostSdrQuick(pShaderBytecode, (size_t)BytecodeLength)) {
					(void)TrySetPsSdrGammaTag(*ppPixelShader, kSdrPsTagFailed);
					g_sdrRewriteFailures.fetch_add(1u, std::memory_order_acq_rel);
				}
				return origHr;
			}

			// !active: create stock shader; stamp tag 2u if BoostSDRLuminance-class.
			const HRESULT hr = CallCreatePixelShaderTrampoline(
				orig, pThis, pShaderBytecode, BytecodeLength, pClassLinkage, ppPixelShader);
			if (hooksReady && SUCCEEDED(hr) && ppPixelShader && *ppPixelShader &&
			    ContainsMsBoostSdrQuick(pShaderBytecode, (size_t)BytecodeLength)) {
				(void)TrySetPsSdrGammaTag(*ppPixelShader, kSdrPsTagStock);
			}
			return hr;
		}

		return CallCreatePixelShaderTrampoline(
			orig, pThis, pShaderBytecode, BytecodeLength, pClassLinkage, ppPixelShader);
	}

	// A Phase 2 fault ends all splicing of this injection: the live latch is no longer maintained, and the passive mode
	// below (device tags) knows nothing of the shaders live mode spliced. Every shader is created as DWM asked for it.
	if (g_sdrPhase2Faulted.load(std::memory_order_acquire)) {
		return CallCreatePixelShaderTrampoline(
			orig, pThis, pShaderBytecode, BytecodeLength, pClassLinkage, ppPixelShader);
	}

	// -------------------------------------------------------------------------
	// Passive Fallback Mode (g_sdrLiveCapability == 0):
	// Preserves exact pre-CP4 behavior (device-level POD tag, M1 kSdrGammaTagStock guard,
	// Win+Ctrl+Shift+B fresh-device live-revert).
	// -------------------------------------------------------------------------
	const uint32_t sharedFlags = g_sharedGlobalFlags.load(std::memory_order_acquire);
	const bool active = hooksReady &&
	                    ((sharedFlags & DWM_HOOK_GLOBAL_SDR_GAMMA22_HOOK) != 0u);
	const bool acmGuard = active && ((sharedFlags & DWM_HOOK_GLOBAL_SDR_GAMMA22_ACM_GUARD) != 0u);

	if (active && pClassLinkage == NULL && pShaderBytecode && BytecodeLength >= 64u) {
		// M1: never half-splice a device that InitializeStuff already stamped as stock.
		uint32_t existingTag = 0u;
		const bool lockedStock = TryGetDeviceSdrGammaTag(pThis, &existingTag) && existingTag == kSdrGammaTagStock;
		void* rewritten = NULL;
		size_t rewrittenLen = 0u;
		uint32_t matchCount = 0u;
		if (!lockedStock &&
		    RewriteBoostSdrPsHeapEx(pShaderBytecode, (size_t)BytecodeLength, acmGuard,
		                            &rewritten, &rewrittenLen, &matchCount)) {
			const HRESULT hr = CallCreatePixelShaderTrampoline(
				orig, pThis, rewritten, rewrittenLen, pClassLinkage, ppPixelShader);
			HeapFree(GetProcessHeap(), 0, rewritten);
			rewritten = NULL;
			if (SUCCEEDED(hr)) {
				if (ppPixelShader && *ppPixelShader) {
					const uint32_t cnt = g_sdrSpliceCount.fetch_add(1u, std::memory_order_acq_rel) + 1u;
					// Clamp tag below kSdrGammaTagStock so it can never alias the stock sentinel.
					const uint32_t safeTag = (cnt < kSdrGammaTagStock) ? cnt : (kSdrGammaTagStock - 1u);
					(void)TrySetDeviceSdrGammaTag(pThis, safeTag);
					SignalDwmSdrGammaEvent();
					if (cnt == 1u) {
						g_sdrRevertLogged.store(false, std::memory_order_relaxed);
						char msg[192];
						snprintf(msg, sizeof(msg),
							"SDR Gamma 2.2: rewrote linked BoostSDRLuminance PS (%zu -> %zu bytes, %u block%s)",
							(size_t)BytecodeLength, rewrittenLen, (unsigned)matchCount,
							matchCount == 1u ? "" : "s");
						log_to_file(msg);
					}
				}
				return hr;
			}
			// Fail open: if CreatePixelShader refused the rewritten shader for any reason, create original untouched.
			if (!g_sdrFallbackLogged.exchange(true, std::memory_order_relaxed)) {
				char msg[160];
				snprintf(msg, sizeof(msg),
					"SDR Gamma 2.2: CreatePixelShader rejected rewritten PS (0x%08lX, %zu -> %zu bytes) — falling back to original",
					(unsigned long)hr, (size_t)BytecodeLength, rewrittenLen);
				log_to_file(msg);
			}
		}
	}

	const HRESULT hr = CallCreatePixelShaderTrampoline(
		orig, pThis, pShaderBytecode, BytecodeLength, pClassLinkage, ppPixelShader);

	// Live-revert path: when disabled, if a fresh untagged ID3D11Device compiles an original
	// BoostSDRLuminance PS, clear the splice latch and reset the dwm.exe kernel marker.
	// M2: ignore a secondary WARP helper device once a real hardware render device has been observed.
	if (hooksReady && !active && SUCCEEDED(hr) && ppPixelShader && *ppPixelShader &&
	    pShaderBytecode && BytecodeLength >= 64u &&
	    g_sdrSpliceCount.load(std::memory_order_acquire) != 0u &&
	    ContainsMsBoostSdrQuick(pShaderBytecode, (size_t)BytecodeLength)) {
		bool allowRevert = true;
#ifndef DLUT_HOOK_TESTING
		if (g_sawHardwareRenderDevice.load(std::memory_order_acquire) && IsWarpDeviceSeh(pThis)) {
			allowRevert = false;
		}
#endif
		uint32_t tag = 0u;
		if (allowRevert && (!TryGetDeviceSdrGammaTag(pThis, &tag) || tag == 0u || tag == kSdrGammaTagStock)) {
			g_sdrSpliceCount.store(0u, std::memory_order_release);
			ResetDwmSdrGammaEvent();
			if (!g_sdrRevertLogged.exchange(true, std::memory_order_relaxed)) {
				log_to_file("SDR Gamma 2.2: fresh untagged D3D11 device created original BoostSDRLuminance PS — live-reverted splice state");
			}
		}
	}

	return hr;
}
