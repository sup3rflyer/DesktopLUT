// DesktopLUT DWM Hook - hook_sdr_gamma.h
// Opt-in per-surface SDR 2.2 gamma in Windows HDR composition by intercepting
// ID3D11Device::CreatePixelShader and surgically rewriting Microsoft's inlined
// BoostSDRLuminance SM4/SM5 block inside dwmcore.dll's linked pixel shaders.
#pragma once

#include <d3d11.h>
#include <stddef.h>
#include <stdint.h>
#include <atomic>

struct DwmHookCallGate;
struct DwmHookResolution;
struct DwmHookSdrGammaStatus;

typedef HRESULT (STDMETHODCALLTYPE *PFN_ID3D11Device_CreatePixelShader)(
	ID3D11Device* pThis,
	const void* pShaderBytecode,
	SIZE_T BytecodeLength,
	ID3D11ClassLinkage* pClassLinkage,
	ID3D11PixelShader** ppPixelShader);

PFN_ID3D11Device_CreatePixelShader ResolveD3D11CreatePixelShader();

void ConfigureSdrGammaHook(DwmHookCallGate* callGate, std::atomic<bool>* hooksInstalled);
void SetCreatePixelShaderOriginal(PFN_ID3D11Device_CreatePixelShader orig);
void SetCreatePixelShaderTarget(PFN_ID3D11Device_CreatePixelShader target);
PFN_ID3D11Device_CreatePixelShader GetCreatePixelShaderTarget();

HRESULT STDMETHODCALLTYPE ID3D11Device_CreatePixelShader_Detour(
	ID3D11Device* pThis,
	const void* pShaderBytecode,
	SIZE_T BytecodeLength,
	ID3D11ClassLinkage* pClassLinkage,
	ID3D11PixelShader** ppPixelShader);

void SyncSdrGammaStateForDevice(ID3D11Device* dev);

uint32_t GetSdrGammaSpliceCount();
void SetSdrGammaHookArmed(bool armed);
bool GetSdrGammaHookArmed();
// Bitmask of DWM_HOOK_SDR_GAMMA_FLAG_* (armed, live-evict capable, latched, acm-guarded).
uint32_t GetSdrGammaArmedFlags();
bool GetSdrGammaLatched();
// What this injection installed (DWM_HOOK_CAP_*, shared/dwm_hook_config.h): set once by the attach worker before the
// hooks go live, stamped into DwmHookSdrGammaStatus::hookCaps of every status published from then on.
void SetDwmHookAttachCaps(uint32_t caps);
// True when the current dwm.exe process's manual-reset splice kernel event is signaled (or, under
// DLUT_HOOK_TESTING, when GetSdrGammaSpliceCount() > 0). Used by dllmain's attach gate so a resident
// hook stays alive while spliced to observe live-revert on toggle off / exit / device reset.
bool IsSdrGammaEventSignaledLocal();

// CP4 two-phase resource-list live eviction (called from AttachWorkerThread / COverlayContext::Present / HookUninitialize).
void ConfigureSdrGammaLiveEvict(const unsigned char* dwmcoreBase, size_t dwmcoreSize, const DwmHookResolution& res);
void ResetSdrGammaLiveEvictState();
// Runs on DWM's composition render thread at the top of Present (inside DwmHookCallScope) whenever
// want/acmGuard differs from the render-thread latch or an attach census/repair is pending.
void SdrGammaPresentSweepIfNeeded();
void ReadSdrGammaStatusSnapshot(DwmHookSdrGammaStatus* out);

// Pure SEH heap-allocating helpers (also used by tests).
bool SpliceBoostSdrGamma22Heap(const void* src, size_t srcLen, void** outBuf, size_t* outLen);
bool RewriteBoostSdrPsHeap(const void* src, size_t srcLen, void** outBuf, size_t* outLen, uint32_t* outMatchCount = nullptr);
bool RewriteBoostSdrPsHeapEx(const void* src, size_t srcLen, bool acmGuard, void** outBuf, size_t* outLen, uint32_t* outMatchCount = nullptr);

#ifdef DLUT_HOOK_TESTING
void ResetSdrGammaHookTestState();
// Expose the POD GUIDs so unit tests can inspect ID3D11Device / ID3D11PixelShader GetPrivateData directly.
extern const GUID kDlutSdrGamma22DeviceGuid;
extern const GUID kDlutSdrGammaPsGuid;
// Sentinel POD value stamped on an already-rendering stock device in passive mode (M1: prevents half-splicing).
static constexpr uint32_t kDlutSdrGammaStockDeviceTag = 0x80000000u;
#endif
