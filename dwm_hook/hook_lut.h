#pragma once
#include <stdint.h>

// Forward declarations
struct ID3D11Device;
struct ID3D11ShaderResourceView;

// LUT data for a single monitor
struct lutData
{
	int left;
	int top;
	int size;
	bool isHdr;
	ID3D11ShaderResourceView* textureView;
	float* rawLut;
	uint32_t liveGen;          // 0 = staged at attach; >0 = hot-delivered generation (DwmHookLutBlob)
};

// Refcounted snapshot of a monitor's active 3D LUT SRV for one Present (caller calls srv->Release()).
struct BoundLut
{
	ID3D11ShaderResourceView* srv;
	int size;
	uintptr_t cacheKey;        // uniquely identifies textureView / generation for FALD lutPassKey
};

// LUT index calculation
unsigned int lut_index(unsigned int b, unsigned int g, unsigned int r, unsigned int c, unsigned int lut_size);

#define LUT_ACCESS_INDEX(lut, b, g, r, c, lut_size) (*((float*)(lut) + lut_index(b, g, r, c, lut_size)))

// LUT state (extern — defined in hook_lut.cpp)
extern int numLuts;
extern lutData* luts;

// Active-LUT target set: fixed-size array so Set/Unset/IsLUTActive can't race
// via realloc if DWM ever calls Present-hooks on multiple threads concurrently.
#define MAX_LUT_TARGETS 64
extern int numLutTargets;
extern void* lutTargets[MAX_LUT_TARGETS];

// LUT management functions
// ParseLUT reads the host's binary staged LUT (shared/dwm_hook_lut_bin.h, "<left>_<top>[_hdr].dlut") or, for a
// file without its magic, a text .cube. On failure the lut is left as it was and nothing is allocated.
bool ParseLUT(lutData* lut, char* filename);
bool AddLUTs(char* folder);
bool IsLUTActive(void* target);
void SetLUTActive(void* target);
void UnsetLUTActive(void* target);
void ClearLUTTargets();

// Hot 3D LUT delivery (DwmHookLutBlob): checks if the host published a newer LUT generation for
// (left, top) in SDR or HDR, opens Global\DesktopLUT_DwmHook_LutBlob_<hostPid>_<gen>, copies and
// validates payload off g_lutTableLock, creates the 3D texture off-lock, swaps the SRV pointer under
// g_lutTableLock, and writes ackStatus + ackGen. Try-locked so concurrent Presents never block.
void SyncHotLutDelivery(ID3D11Device* dev, int left, int top, uint32_t hostPid, const uint32_t lutGen[2]);

// Thread-safe lookup returning an AddRef'd SRV (or srv==NULL when none exists). Caller must Release() srv.
BoundLut AcquireMonitorLutSRV(ID3D11Device* dev, int left, int top, bool hdr);

// Number of currently populated LUT slots (thread-safe, reflects hot-delivered / cleared LUTs).
int GetActiveLutCount();

// Query last applied hot LUT generations for telemetry (outGen[0]=SDR, outGen[1]=HDR).
void GetAppliedLutGens(int left, int top, uint32_t outGen[2]);

// Thread-safe check for whether (left, top) has an active SDR and/or HDR 3D LUT (ignores cleared slots).
void HasMonitorLutForModes(int left, int top, bool& hasSdr, bool& hasHdr);

// Upload attach-staged CPU LUT buffers onto `dev` under g_lutTableLock (called from InitializeStuff).
// Individual bad/OOM LUTs are logged and skipped rather than aborting other displays.
void UploadInitialLuts(ID3D11Device* dev);

// Release all CPU/GPU LUT resources and reset live delivery tracking (called by UninitializeStuff).
void ReleaseAllLuts();
