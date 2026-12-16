#include "pch.h"
#include "hook_render.h"
#include "hook_log.h"
#include "hook_shader.h"
#include "hook_shader_bytecode.h"
#include "hook_lut.h"
#include "hook_fald.h"
#include "hook_sdr_gamma.h"
#include "noise.h"
#include "dwm_hook_config.h"
#include "dwm_hook_security.h"
#include "dwm_hook_resolution.h"   // DwmHookResolution: the loaded dwmcore's identity (CP3 S1 flip diagnostics)
#include "peak_detect.h"
#include "dirty_cover.h"

#include <string>
#include <sstream>
#include <iomanip>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <climits>

// Defined in dllmain.cpp
extern bool isWindows11;
extern bool isWindows11_24h2;
extern bool isWindows11_25h2;
extern const int COverlayContext_DeviceClipBox_offset;
extern int COverlayContext_DeviceClipBox_offset_w11;
extern int COverlayContext_DeviceClipBox_offset_w11_24h2;

// D3D11 resource globals
ID3D11Device* device;
ID3D11DeviceContext* deviceContext;
ID3D11VertexShader* vertexShader;
ID3D11PixelShader* pixelShader;
ID3D11InputLayout* inputLayout;

// Loaded dwmcore.dll module bounds (set by dllmain.cpp) for validating SEH-guarded vtable calls.
uintptr_t g_dwmcoreBase = 0;
uintptr_t g_dwmcoreEnd = 0;

static constexpr int HOOK_STAGING_SLOTS = 4;  // 0=BGRA8, 1=FP16, 2=RGBA8, 3=R10G10B10A2
static constexpr int HOOK_MAX_BATCH_RECTS = 64;
// How far outside a dirty rect the FP16 deband changes pixels (its taps reach <= 3.5 px, hook_shader.h).
static constexpr int HOOK_DEBAND_MARGIN_PX = 4;

ID3D11Buffer* vertexBuffer;
UINT numVerts;
UINT stride;
UINT offset;

D3D11_TEXTURE2D_DESC textureDesc[HOOK_STAGING_SLOTS];

ID3D11SamplerState* samplerState;
ID3D11Texture2D* texture[HOOK_STAGING_SLOTS];
ID3D11ShaderResourceView* textureView[HOOK_STAGING_SLOTS];

ID3D11BlendState* defaultBlendState = NULL;
ID3D11RasterizerState* defaultRasterizerState = NULL;
ID3D11DepthStencilState* defaultDepthStencilState = NULL;

// Protects g_monitorHdrStates, g_localTonemap, g_localFald across Present and DirectFlip threads.
SRWLOCK g_hookStateLock = SRWLOCK_INIT;

static void* s_cachedContexts[16] = {};
static int s_numCachedContexts = 0;

struct ComReleaseGuard {
	IUnknown* p = NULL;
	explicit ComReleaseGuard(IUnknown* ptr = NULL) : p(ptr) {}
	~ComReleaseGuard() { if (p) p->Release(); }
	ComReleaseGuard(const ComReleaseGuard&) = delete;
	ComReleaseGuard& operator=(const ComReleaseGuard&) = delete;
};

ID3D11SamplerState* noiseSamplerState;
ID3D11ShaderResourceView* noiseTextureView;

ID3D11Buffer* constantBuffer;
ID3D11Buffer* extraConstantBuffer;   // CP5 b2: deband, CAT16 circadian warmth, in-DWM analysis (80 B)

// Live edit preview (shared/dwm_hook_config.h DwmHookMhcPreview): the display's MHC profile, applied as the last step
// of the pass while its scanout runs an identity profile. Synced from the host's block when the generation moves.
// s_mhcStageLock serializes sync/release against concurrent Present threads (steady-state presents only do an atomic
// load on s_mhcHaveGen / s_standHaveGen, plus a brief shared lock to AddRef the bound COM views).
static SRWLOCK s_mhcStageLock = SRWLOCK_INIT;
std::atomic<unsigned int> g_mhcPreviewWantGen{ 0 };
static std::atomic<unsigned int> s_mhcHaveGen{ 0 }; // generation on the texture (0 = none), published AFTER upload
static HANDLE s_mhcMap = NULL;
static DwmHookMhcPreview* s_mhcView = NULL;
static unsigned long long s_mhcNextOpenTick = 0;    // a missing mapping is retried rarely, never per present
static DwmHookMhcPreview s_mhcCopy;                 // the seqlock copy (49 KB: static, never on the present stack)
static ID3D11Texture2D* s_mhcTex = NULL;            // t6: the three LUTs, one row per channel
static ID3D11ShaderResourceView* s_mhcSRV = NULL;
static ID3D11Buffer* s_mhcCB = NULL;                // b1: the matrix rows; .w = on, LUT entries, 0
static struct { bool on; int left, top; bool hdr; } s_mhc = {};

// Standing MHC stages (shared/dwm_hook_config.h DwmHookMhcStanding): the same last step of the pass, standing, for a
// display Windows cannot send its calibration to. One slot per entry of the host's block; the preview above wins on
// the display it edits.
std::atomic<unsigned int> g_mhcStandingWantGen{ 0 };
std::atomic<uint32_t> g_sharedGlobalFlags{ 0 };

// ---------------------------------------------------------------------------
// Per-monitor hook telemetry, DLL -> host (seqlock-guarded, zero-syscall steady state)
// ---------------------------------------------------------------------------
static SRWLOCK s_telemetryLock = SRWLOCK_INIT;
static SRWLOCK s_telemetrySlotLocks[MAX_DWM_HOOK_MONITORS] = {
	SRWLOCK_INIT, SRWLOCK_INIT, SRWLOCK_INIT, SRWLOCK_INIT,
	SRWLOCK_INIT, SRWLOCK_INIT, SRWLOCK_INIT, SRWLOCK_INIT
};
static HANDLE s_telemetryMap = NULL;
static DwmHookTelemetryBlock* s_telemetryView = NULL;
static unsigned int s_telemetryOpenTick = 0;
static unsigned int s_telemetryOpenFails = 0;
// The view covers DwmHookTelemetryBlockV2 (608 B: the CP4 status tail). False = only the v1 head is mapped (an older
// host made a 536-byte section): nothing past sizeof(DwmHookTelemetryBlock) is ever read or written.
static bool s_telemetryHasV2 = false;
// The CP4 status tail's single writer (never waited on: a present that finds it busy publishes on a later one).
static SRWLOCK s_telemetrySdrLock = SRWLOCK_INIT;
// The last status published into the tail (seq / magic / version zeroed), under s_telemetrySdrLock.
static DwmHookSdrGammaStatus s_sdrStatusPublished = {};
// Read by the per-present gate without the lock (relaxed: a stale value only costs or saves one snapshot read).
static std::atomic<uint32_t> s_sdrFlagsPublished{ 0u };
static std::atomic<bool> s_sdrStatusEverPublished{ false };

static_assert(offsetof(DwmHookSdrGammaStatus, seq) == 8, "DwmHookSdrGammaStatus: magic, version, then seq");

// DWM_HOOK_SDR_GAMMA_FLAG_* for DwmHookTelemetryBlock::sdrGammaHookArmed. Legacy readers take any nonzero value as
// "armed", so the other bits are only published while bit 0 (the detour) is set; without it the word is 0 (the
// V2 tail still carries capability / latch / counters).
static uint32_t TelemetrySdrGammaFlags()
{
	const uint32_t f = GetSdrGammaArmedFlags();
	return (f & DWM_HOOK_SDR_GAMMA_FLAG_ARMED) ? f : 0u;
}

// Seqlock write of the CP4 status tail: odd while writing, even when consistent (the host retries on odd / changed).
// InterlockedExchange is a full barrier (CPU and compiler): the field stores cannot move outside the odd window.
static void WriteSdrGammaStatusTail(DwmHookTelemetryBlockV2* v2, const DwmHookSdrGammaStatus& st)
{
	DwmHookSdrGammaStatus& dst = v2->sdrGamma;
	const uint32_t baseSeq = dst.seq & ~1u;
	InterlockedExchange((volatile LONG*)&dst.seq, (LONG)(baseSeq + 1u));
	dst.magic = DWM_HOOK_SDR_STATUS_MAGIC;
	dst.version = DWM_HOOK_SDR_STATUS_VERSION;
	const size_t after = offsetof(DwmHookSdrGammaStatus, seq) + sizeof(uint32_t);
	memcpy((unsigned char*)&dst + after, (const unsigned char*)&st + after, sizeof(DwmHookSdrGammaStatus) - after);
	InterlockedExchange((volatile LONG*)&dst.seq, (LONG)(baseSeq + 2u));
}

// Called with s_telemetryLock held (shared or exclusive) and s_telemetryView non-null. `armedFlags` = this call's
// GetSdrGammaArmedFlags(). The status snapshot is read only while CP4 is in play (any flag bit, or the last published
// flags were nonzero) or on the first publish: a user who never opted in pays one integer compare per present.
static void PublishSdrGammaStatusIfChanged(uint32_t armedFlags, bool force)
{
	if (!s_telemetryHasV2 || !s_telemetryView) return;
	if (!force && armedFlags == 0u && s_sdrFlagsPublished.load(std::memory_order_relaxed) == 0u &&
	    s_sdrStatusEverPublished.load(std::memory_order_relaxed))
		return;
	if (!TryAcquireSRWLockExclusive(&s_telemetrySdrLock)) return;
	DwmHookSdrGammaStatus st;
	memset(&st, 0, sizeof(st));
	ReadSdrGammaStatusSnapshot(&st);
	st.magic = 0u;
	st.version = 0u;
	st.seq = 0u;
	// Whole-struct compare: serial / latched / capability, and also counters that move between sweeps
	// (rewriteFailures from CreatePixelShader, acmGuarded on a template change).
	const bool ever = s_sdrStatusEverPublished.load(std::memory_order_relaxed);
	if (force || !ever || memcmp(&st, &s_sdrStatusPublished, sizeof(st)) != 0) {
		WriteSdrGammaStatusTail(reinterpret_cast<DwmHookTelemetryBlockV2*>(s_telemetryView), st);
		memcpy(&s_sdrStatusPublished, &st, sizeof(st));
		s_sdrStatusEverPublished.store(true, std::memory_order_relaxed);
	}
	s_sdrFlagsPublished.store(armedFlags, std::memory_order_relaxed);
	ReleaseSRWLockExclusive(&s_telemetrySdrLock);
}

static void EnsureTelemetryMapped()
{
#ifdef DLUT_HOOK_TESTING
	return;   // unit tests never touch a real running DesktopLUT host's section
#else
	if (s_telemetryView || s_telemetryOpenFails >= 4u) return;
	const unsigned int tick = s_telemetryOpenTick++;
	const unsigned int wantTick = (s_telemetryOpenFails == 0u) ? 0u :
	                              (s_telemetryOpenFails == 1u) ? 120u :
	                              (s_telemetryOpenFails == 2u) ? 600u : 1800u;
	if (tick < wantTick) return;
	if (!TryAcquireSRWLockExclusive(&s_telemetryLock)) return;
	if (!s_telemetryView && s_telemetryOpenFails < 4u) {
		// Open with FILE_MAP_READ | FILE_MAP_WRITE only (no READ_CONTROL — SectionShared ACE grants 0x7 to
		// Window Managers S-1-5-90-0; Global\DesktopLUT_DwmHook_Config is already the root of trust).
		HANDLE h = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, DWM_HOOK_TELEMETRY_NAME);
		if (h) {
			// V2 (head + CP4 status tail) first; a section an older host made is only 536 bytes and refuses the
			// longer view, then the head alone is mapped and the tail is never touched.
			void* v = MapViewOfFile(h, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(DwmHookTelemetryBlockV2));
			bool hasV2 = (v != NULL);
			if (!v) v = MapViewOfFile(h, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(DwmHookTelemetryBlock));
			if (v) {
				s_telemetryMap = h;
				s_telemetryView = (DwmHookTelemetryBlock*)v;
				s_telemetryHasV2 = hasV2;
				s_telemetryView->magic = DWM_HOOK_TELEMETRY_MAGIC;
				s_telemetryView->version = DWM_HOOK_TELEMETRY_VERSION;
				InterlockedExchange((volatile LONG*)&s_telemetryView->dwmPid, (LONG)GetCurrentProcessId());
				InterlockedExchange((volatile LONG*)&s_telemetryView->sdrGammaSpliceCount, (LONG)GetSdrGammaSpliceCount());
				const uint32_t sdrFlags = TelemetrySdrGammaFlags();
				InterlockedExchange((volatile LONG*)&s_telemetryView->sdrGammaHookArmed, (LONG)sdrFlags);
				PublishSdrGammaStatusIfChanged(sdrFlags, true);
			} else {
				CloseHandle(h);
				s_telemetryOpenFails++;
			}
		} else {
			s_telemetryOpenFails++;
		}
	}
	ReleaseSRWLockExclusive(&s_telemetryLock);
#endif
}

void ReleaseTelemetryMapping()
{
	AcquireSRWLockExclusive(&s_telemetryLock);
	if (s_telemetryView) { UnmapViewOfFile(s_telemetryView); s_telemetryView = NULL; }
	if (s_telemetryMap) { CloseHandle(s_telemetryMap); s_telemetryMap = NULL; }
	s_telemetryHasV2 = false;
	s_telemetryOpenTick = 0;
	s_telemetryOpenFails = 0;
	// A re-mapped view (possibly a new host's section) gets a fresh first publish.
	AcquireSRWLockExclusive(&s_telemetrySdrLock);
	memset(&s_sdrStatusPublished, 0, sizeof(s_sdrStatusPublished));
	s_sdrFlagsPublished.store(0u, std::memory_order_relaxed);
	s_sdrStatusEverPublished.store(false, std::memory_order_relaxed);
	ReleaseSRWLockExclusive(&s_telemetrySdrLock);
	ReleaseSRWLockExclusive(&s_telemetryLock);
}

void PublishHookAttachStatus()
{
	EnsureTelemetryMapped();
	// Waiting is fine here (the attach worker, never a present). No view yet: the first present that maps it publishes.
	AcquireSRWLockShared(&s_telemetryLock);
	if (s_telemetryView) {
		const uint32_t sdrFlags = TelemetrySdrGammaFlags();
		InterlockedExchange((volatile LONG*)&s_telemetryView->sdrGammaHookArmed, (LONG)sdrFlags);
		PublishSdrGammaStatusIfChanged(sdrFlags, true);
	}
	ReleaseSRWLockShared(&s_telemetryLock);
}

static void RecordMonitorTelemetry(int left, int top, const MonitorHdrState* monInfo,
                                   uint32_t dxgiFmt, uint32_t colorMode, uint32_t routingMethod,
                                   uint32_t bypassFlags, bool lutDrawn, bool faldDrawn)
{
	EnsureTelemetryMapped();
	if (!TryAcquireSRWLockShared(&s_telemetryLock)) return;
	DwmHookTelemetryBlock* blk = s_telemetryView;
	if (!blk) {
		ReleaseSRWLockShared(&s_telemetryLock);
		return;
	}

	int slotIdx = -1;
	uint32_t curActive = blk->activeSlots;
	if (curActive > MAX_DWM_HOOK_MONITORS) curActive = MAX_DWM_HOOK_MONITORS;
	for (uint32_t i = 0; i < curActive; i++) {
		if (blk->slots[i].left == left && blk->slots[i].top == top) {
			slotIdx = (int)i;
			break;
		}
	}
	if (slotIdx < 0 && curActive < MAX_DWM_HOOK_MONITORS) {
		ReleaseSRWLockShared(&s_telemetryLock);
		if (!TryAcquireSRWLockExclusive(&s_telemetryLock)) return;
		blk = s_telemetryView;
		if (!blk) {
			ReleaseSRWLockExclusive(&s_telemetryLock);
			return;
		}
		curActive = blk->activeSlots;
		if (curActive > MAX_DWM_HOOK_MONITORS) curActive = MAX_DWM_HOOK_MONITORS;
		for (uint32_t i = 0; i < curActive; i++) {
			if (blk->slots[i].left == left && blk->slots[i].top == top) {
				slotIdx = (int)i;
				break;
			}
		}
		if (slotIdx < 0 && curActive < MAX_DWM_HOOK_MONITORS) {
			slotIdx = (int)curActive;
			memset(&blk->slots[slotIdx], 0, sizeof(DwmHookMonitorTelemetry));
			blk->slots[slotIdx].left = left;
			blk->slots[slotIdx].top = top;
			InterlockedExchange((volatile LONG*)&blk->activeSlots, (LONG)(curActive + 1));
		}
		ReleaseSRWLockExclusive(&s_telemetryLock);
		if (slotIdx < 0) return;
		if (!TryAcquireSRWLockShared(&s_telemetryLock)) return;
		blk = s_telemetryView;
		if (!blk) {
			ReleaseSRWLockShared(&s_telemetryLock);
			return;
		}
	}
	if (slotIdx < 0 || slotIdx >= MAX_DWM_HOOK_MONITORS) {
		ReleaseSRWLockShared(&s_telemetryLock);
		return;
	}

	uint32_t gens[2] = { 0, 0 };
	GetAppliedLutGens(left, top, gens);

	if (TryAcquireSRWLockExclusive(&s_telemetrySlotLocks[slotIdx])) {
		DwmHookMonitorTelemetry& s = blk->slots[slotIdx];
		const uint32_t baseSeq = (s.seq & ~1u);
		InterlockedExchange((volatile LONG*)&s.seq, (LONG)(baseSeq + 1u));
		if (monInfo && monInfo->identityValid) {
			s.adapterLuidLow = monInfo->adapterLuidLow;
			s.adapterLuidHigh = monInfo->adapterLuidHigh;
			s.vidPnSourceId = monInfo->vidPnSourceId;
			s.vidPnTargetId = monInfo->vidPnTargetId;
		}
		if (dxgiFmt != 0) s.dxgiFormat = dxgiFmt;
		s.colorMode = (uint16_t)colorMode;
		s.routingMethod = (uint16_t)routingMethod;
		s.bypassFlags = bypassFlags;
		s.appliedLutGen[0] = gens[0];
		s.appliedLutGen[1] = gens[1];
		s.presentCount = s.presentCount + 1u;
		if (lutDrawn) s.lutDrawnCount = s.lutDrawnCount + 1u;
		if (faldDrawn) s.faldDrawnCount = s.faldDrawnCount + 1u;
		s.lastTickMs = GetTickCount();
		InterlockedExchange((volatile LONG*)&s.seq, (LONG)(baseSeq + 2u));
		ReleaseSRWLockExclusive(&s_telemetrySlotLocks[slotIdx]);
	}
	InterlockedExchange((volatile LONG*)&blk->sdrGammaSpliceCount, (LONG)GetSdrGammaSpliceCount());
	const uint32_t sdrFlags = TelemetrySdrGammaFlags();
	InterlockedExchange((volatile LONG*)&blk->sdrGammaHookArmed, (LONG)sdrFlags);
	PublishSdrGammaStatusIfChanged(sdrFlags, false);
	ReleaseSRWLockShared(&s_telemetryLock);
}
static std::atomic<unsigned int> s_standHaveGen{ 0 }; // block generation slots were synced to (0 = none), published AFTER upload
static HANDLE s_standMap = NULL;
static DwmHookMhcStanding* s_standView = NULL;
static unsigned long long s_standNextOpenTick = 0;  // a missing mapping is retried rarely, never per present
static DwmHookMhcStanding s_standCopy;              // the seqlock copy (~394 KB: static, never on the present stack)
struct MhcStandSlot {
	ID3D11Texture2D* tex;                           // t6
	ID3D11ShaderResourceView* srv;
	ID3D11Buffer* cb;                               // b1
	bool on;
	int left, top;
	bool hdr;
	unsigned int contentGen;                        // the entry content on the texture (0 = none)
	unsigned int refusedGen;                        // an entry content refused once: never retried
};
static MhcStandSlot s_stand[MAX_DWM_HOOK_MONITORS] = {};

// PQ transfer function LUTs (for ICtCp tonemapping)
ID3D11Texture2D* pqOetfTexture = NULL;
ID3D11ShaderResourceView* pqOetfSRV = NULL;
ID3D11Texture2D* pqEotfTexture = NULL;
ID3D11ShaderResourceView* pqEotfSRV = NULL;
ID3D11SamplerState* linearSamplerState = NULL;

// Peak detection compute shader resources (shaders + dispatch shared with the overlay: shared/peak_detect.h)
ID3D11ComputeShader* peakDetectCS = NULL;   // pass 1: dense reduction (every 4th pixel) -> raw max
ID3D11ComputeShader* peakSmoothCS = NULL;   // pass 2: temporal smoothing -> PQ peak
ID3D11Buffer* peakCB = NULL;               // shared: DispatchPeakDetection rewrites it every call
ID3D11Buffer* peakArgsBuf = NULL;          // shared: the smoothing pass's draw arguments (peak_detect.h CreatePeakArgsBuffer):
ID3D11UnorderedAccessView* peakArgsUAV = NULL;   // the LUT pass's full-frame quad iff the peak moved this present, and the
                                           // FALD layer's "the frame changed everywhere" word (written and consumed within
                                           // one present, so one buffer serves every monitor)

// Per-monitor peak state. The smoothing pass reads the previous smoothed peak, so one shared pair
// smoothed each HDR monitor's peak against the other monitor's frames. One slot per monitor
// position (the key FindTonemapForMonitor / the LUT lookup route by), created lazily on the first
// dynamic-tonemap present for that monitor, recycled LRU when a 17th position appears, released in
// UninitializeStuff.
struct HookPeakSlot {
	ID3D11Texture2D* peakTexture;           // 1x1 R32_FLOAT smoothed PQ peak (u0 / PS t5)
	ID3D11UnorderedAccessView* peakUAV;
	ID3D11ShaderResourceView* peakSRV;
	ID3D11Texture2D* rawTexture;            // 1x1 R32_UINT raw max (InterlockedMax target, reset by pass 2)
	ID3D11UnorderedAccessView* rawUAV;
	bool createFailed;                      // don't retry the allocation on every present

	// Source: THIS monitor's composed frame, the detector's input and the LUT pass's source. The
	// shared staging texture (texture[1]) cannot be the detector's input: it is one texture for every
	// FP16 monitor, so outside this present's dirty rects it holds whichever monitor last covered
	// that region — and the back buffer outside them holds last frame's corrected output. Fed from
	// this monitor's dirty rects BEFORE the detector runs (PeakSourceUpdate); `srcCover` tracks
	// whether every pixel has been refreshed since it went stale (shared/dirty_cover.h). Until then
	// the not-yet-refreshed part reads as black (the peak can only undershoot, towards the floor)
	// and the host is asked for one full-screen recomposition. Allocated on the first dynamic-peak
	// present of the monitor, never per frame; freed after PEAK_SRC_RELEASE_AFTER presents unused.
	ID3D11Texture2D* srcTexture;
	ID3D11ShaderResourceView* srcSRV;
	UINT srcWidth, srcHeight;
	DXGI_FORMAT srcFormat;
	bool srcCreateFailed;                   // per size/format: fall back to the shared staging texture
	bool srcPrimeRequested;                 // asked the host for a recompose since the copy was last primed
	unsigned int srcOffPresents;            // consecutive presents of this monitor that did not feed it
	DirtyCover srcCover;
	long long lastDispatchQpc;              // CP4: wall-clock QPC of previous peak dispatch (for Hz-independent EMA)
};
static const int MAX_PEAK_SLOTS = 16;
static const unsigned int PEAK_SRC_COVER_TILE = 32u;       // priming coverage granularity (px)
static const unsigned int PEAK_SRC_RELEASE_AFTER = 600u;   // presents unused before the source copy is freed
static PeakSlotKey g_peakSlotKeys[MAX_PEAK_SLOTS] = {};
static HookPeakSlot g_peakSlots[MAX_PEAK_SLOTS] = {};
static unsigned long long g_peakSlotClock = 0;

static void ReleasePeakSource(HookPeakSlot& s) {
	RELEASE_IF_NOT_NULL(s.srcSRV)
	RELEASE_IF_NOT_NULL(s.srcTexture)
	s.srcWidth = s.srcHeight = 0;
	s.srcFormat = DXGI_FORMAT_UNKNOWN;
	s.srcPrimeRequested = false;
	s.srcOffPresents = 0;
	s.srcCover = DirtyCover();
}

static void ReleasePeakSlot(HookPeakSlot& s) {
	RELEASE_IF_NOT_NULL(s.peakSRV)
	RELEASE_IF_NOT_NULL(s.peakUAV)
	RELEASE_IF_NOT_NULL(s.peakTexture)
	RELEASE_IF_NOT_NULL(s.rawUAV)
	RELEASE_IF_NOT_NULL(s.rawTexture)
	ReleasePeakSource(s);
	s.srcCreateFailed = false;
}

static void ReleasePeakSlots() {
	for (int i = 0; i < MAX_PEAK_SLOTS; i++) {
		ReleasePeakSlot(g_peakSlots[i]);
		g_peakSlots[i].createFailed = false;
		g_peakSlotKeys[i] = {};
	}
	g_peakSlotClock = 0;
}

// All-or-nothing: on failure the slot is left empty and flagged (never partially bound).
static bool CreatePeakSlot(HookPeakSlot& s) {
	try {
		D3D11_TEXTURE2D_DESC peakDesc = {};
		peakDesc.Width = 1;
		peakDesc.Height = 1;
		peakDesc.MipLevels = 1;
		peakDesc.ArraySize = 1;
		peakDesc.Format = DXGI_FORMAT_R32_FLOAT;
		peakDesc.SampleDesc.Count = 1;
		peakDesc.Usage = D3D11_USAGE_DEFAULT;
		peakDesc.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
		float zero = 0.0f;
		D3D11_SUBRESOURCE_DATA peakInit = {};
		peakInit.pSysMem = &zero;
		peakInit.SysMemPitch = sizeof(float);
		EXECUTE_WITH_LOG(device->CreateTexture2D(&peakDesc, &peakInit, &s.peakTexture))
		EXECUTE_WITH_LOG(device->CreateUnorderedAccessView((ID3D11Resource*)s.peakTexture, NULL, &s.peakUAV))
		EXECUTE_WITH_LOG(device->CreateShaderResourceView((ID3D11Resource*)s.peakTexture, NULL, &s.peakSRV))
		EXECUTE_WITH_LOG(CreatePeakRawTexture(device, deviceContext, &s.rawTexture, &s.rawUAV))
		return true;
	}
	catch (...) {
		ReleasePeakSlot(s);
		s.createFailed = true;
		log_to_file("WARNING: per-monitor peak state creation failed — dynamic peak falls back to the floor on this monitor");
		return false;
	}
}

// Acquire or reuse the per-monitor slot at (left, top) for clean-copy storage WITHOUT allocating the 1x1 peak
// compute textures (used by FP16 deband when dynamic peak detection is off, and shared with GetPeakSlot when on).
static HookPeakSlot* GetCleanSourceSlot(int left, int top) {
	bool fresh = false;
	int i = AcquirePeakSlot(g_peakSlotKeys, MAX_PEAK_SLOTS, left, top, ++g_peakSlotClock, &fresh);
	if (i < 0) return NULL;
	HookPeakSlot& s = g_peakSlots[i];
	if (fresh) {
		s.createFailed = false;  // a new monitor gets one attempt of its own
		// The source copy holds another monitor's pixels: drop it, the next update allocates anew.
		ReleasePeakSource(s);
		s.srcCreateFailed = false;
		s.lastDispatchQpc = 0;
		if (s.peakUAV) ResetPeakState(deviceContext, s.peakUAV, s.rawUAV);
		char msg[128];
		snprintf(msg, sizeof(msg), "Peak/clean source slot %d assigned to monitor (%d,%d)", i, left, top);
		log_to_file(msg);
	}
	return &s;
}

// The peak state for the monitor at (left, top), created on first use; NULL if unavailable.
// A slot reassigned from another monitor is reset so it does not inherit that monitor's history.
static HookPeakSlot* GetPeakSlot(int left, int top) {
	HookPeakSlot* s = GetCleanSourceSlot(left, top);
	if (!s) return NULL;
	if (!s->peakUAV && !s->createFailed) CreatePeakSlot(*s);
	return (s->peakUAV && s->peakSRV && s->rawUAV) ? s : NULL;
}

static void ResetPeakDispatchQpc(int left, int top) {
	for (int i = 0; i < MAX_PEAK_SLOTS; i++)
		if (g_peakSlotKeys[i].used && g_peakSlotKeys[i].left == left && g_peakSlotKeys[i].top == top)
			g_peakSlots[i].lastDispatchQpc = 0;
}

// A present of this monitor did not feed the source copy (dynamic peak off, the FALD layer's own
// clean copy in use, another mode, a present that never reached RenderLUT): its rects are missing
// from the copy, so it must be re-primed. Frees the copy after PEAK_SRC_RELEASE_AFTER such presents.
static void PeakSourceStale(HookPeakSlot& s) {
	s.lastDispatchQpc = 0;   // next dispatch starts a fresh 1-frame step (no post-idle snap)
	if (!s.srcTexture) return;
	if (s.srcCover.left != s.srcCover.tiles.size()) s.srcCover.Reset();
	// srcPrimeRequested stays set until a priming completes: a monitor that goes stale on every
	// present (a persistent failure) asks the host for one recompose, not one a second.
	if (++s.srcOffPresents > PEAK_SRC_RELEASE_AFTER) {
		ReleasePeakSource(s);
		log_to_file("Peak source copy unused for a while - GPU memory released");
	}
}

static void PeakSourceMarkStale(int left, int top) {
	for (int i = 0; i < MAX_PEAK_SLOTS; i++)
		if (g_peakSlotKeys[i].used && g_peakSlotKeys[i].left == left && g_peakSlotKeys[i].top == top)
			PeakSourceStale(g_peakSlots[i]);
}

static void PeakSourceMarkAllStale() {
	for (int i = 0; i < MAX_PEAK_SLOTS; i++)
		if (g_peakSlotKeys[i].used) PeakSourceStale(g_peakSlots[i]);
}

// Copy this present's dirty rects into the monitor's source copy, (re)creating it at the back
// buffer's size and format. Returns the copy's view, or NULL when it cannot be had (the caller
// falls back to the shared staging texture). Must run before anything reads the frame.
static ID3D11ShaderResourceView* PeakSourceUpdate(HookPeakSlot& s, int left, int top, ID3D11Texture2D* backBuffer,
	const D3D11_TEXTURE2D_DESC& bb, const struct tagRECT* rects, int numRects)
{
	if (s.srcTexture && (s.srcWidth != bb.Width || s.srcHeight != bb.Height || s.srcFormat != bb.Format)) {
		ReleasePeakSource(s);
		s.srcCreateFailed = false;   // a new size gets one attempt of its own
	}
	if (!s.srcTexture) {
		if (s.srcCreateFailed) return NULL;
		try {
			D3D11_TEXTURE2D_DESC d = {};
			d.Width = bb.Width;
			d.Height = bb.Height;
			d.MipLevels = 1;
			d.ArraySize = 1;
			d.Format = bb.Format;
			d.SampleDesc.Count = 1;
			d.Usage = D3D11_USAGE_DEFAULT;
			d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
			EXECUTE_WITH_LOG(device->CreateTexture2D(&d, NULL, &s.srcTexture))
			EXECUTE_WITH_LOG(device->CreateShaderResourceView((ID3D11Resource*)s.srcTexture, NULL, &s.srcSRV))
		}
		catch (...) {
			ReleasePeakSource(s);
			s.srcCreateFailed = true;
			log_to_file("WARNING: peak source copy creation failed - this monitor's dynamic peak reads the shared staging texture");
			return NULL;
		}
		s.srcWidth = bb.Width;
		s.srcHeight = bb.Height;
		s.srcFormat = bb.Format;
		s.srcCover.Init(bb.Width, bb.Height, PEAK_SRC_COVER_TILE);
		char msg[128];
		snprintf(msg, sizeof(msg), "Peak source copy for monitor (%d,%d) created %ux%u", left, top, bb.Width, bb.Height);
		log_to_file(msg);
	}
	s.srcOffPresents = 0;
	const bool wasPrimed = s.srcCover.Primed();
	for (int i = 0; i < numRects; i++) {
		unsigned l, t, r, b;
		if (!s.srcCover.Clip(rects[i].left, rects[i].top, rects[i].right, rects[i].bottom, l, t, r, b)) continue;
		D3D11_BOX box = { l, t, 0, r, b, 1 };
		deviceContext->CopySubresourceRegion((ID3D11Resource*)s.srcTexture, 0, l, t, 0, (ID3D11Resource*)backBuffer, 0, &box);
		if (!wasPrimed) s.srcCover.Mark(l, t, r, b);
	}
	if (!wasPrimed) {
		if (s.srcCover.Primed()) {
			s.srcPrimeRequested = false;
			char msg[128];
			snprintf(msg, sizeof(msg), "Peak source copy for monitor (%d,%d) primed (every pixel refreshed since it went stale)", left, top);
			log_to_file(msg);
		} else if (!s.srcPrimeRequested) {
			// Nothing else recomposes a static desktop. Retried each present until the (throttled) request lands.
			s.srcPrimeRequested = HookRequestFullRecompose();
		}
	}
	return s.srcSRV;
}

// Per-monitor HDR state detected via DXGI output enumeration
MonitorHdrState g_monitorHdrStates[16];
int g_numMonitorHdrStates = 0;
bool g_hdrStatesDetected = false;

bool IsMonitorHdr(int left, int top) {
	AcquireSRWLockShared(&g_hookStateLock);
	bool hdr = false;
	for (int i = 0; i < g_numMonitorHdrStates; i++) {
		if (g_monitorHdrStates[i].left == left && g_monitorHdrStates[i].top == top) {
			hdr = g_monitorHdrStates[i].isHdr;
			break;
		}
	}
	ReleaseSRWLockShared(&g_hookStateLock);
	return hdr;  // default to SDR if unknown (safer — avoids PQ pipeline on SDR content)
}

// Cache: map cOverlayContext pointers to monitor positions (populated via swapchain in ApplyLUT).
// g_contextPosCacheLock is a strict leaf lock protecting cross-thread readers (SelectiveOverlaysEnabled_Helper).
ContextPositionCache g_contextPosCache[16] = {};
int g_numContextPosCache = 0;
static SRWLOCK g_contextPosCacheLock = SRWLOCK_INIT;
static std::atomic<bool> g_selectiveIFlipActiveState{ false };

// ---------------------------------------------------------------------------
// CP3 S2: per-context selective state (hook_render.h SelectiveCtx*). One atomic word per slot: the context address
// in the low 48 bits (a user-mode x64 address always fits) + flags above, so a reader never sees one context's key
// with another's flags and nobody waits on a lock: the Present hook writes, the DirectFlip checks read, on any thread.
// A full table overwrites the context's hashed slot (that context re-enters on its next present).
// ---------------------------------------------------------------------------
static constexpr uint64_t kSelCtxKeyMask   = 0x0000FFFFFFFFFFFFull;
static constexpr uint64_t kSelCtxProtected = 1ull << 48;   // the last present took DWM_HOOK_BYPASS_PROTECTED
static constexpr uint64_t kSelCtxPending   = 1ull << 49;   // the present in progress took it (committed at its end)
static constexpr uint64_t kSelCtxDecValid  = 1ull << 50;   // a decision is cached
static constexpr uint64_t kSelCtxDecRefuse = 1ull << 51;   // the cached decision: refuse DirectFlip
static constexpr int kSelCtxSlots = 16;
static std::atomic<uint64_t> s_selCtx[kSelCtxSlots];

static inline uint64_t SelCtxKey(const void* ctx)
{
	const uint64_t a = (uint64_t)(uintptr_t)ctx;
	if (a == 0 || (a & ~kSelCtxKeyMask) != 0) return 0;   // (0 = cannot be cached: never matches, never stored)
	return a;
}

static void SelCtxClear()
{
	for (int i = 0; i < kSelCtxSlots; i++) s_selCtx[i].store(0, std::memory_order_release);
}

// The context's flags, or false when it has no slot.
static bool SelCtxRead(const void* ctx, uint64_t* bits)
{
	const uint64_t key = SelCtxKey(ctx);
	if (!key) return false;
	for (int i = 0; i < kSelCtxSlots; i++) {
		const uint64_t w = s_selCtx[i].load(std::memory_order_acquire);
		if ((w & kSelCtxKeyMask) == key) { *bits = w & ~kSelCtxKeyMask; return true; }
	}
	return false;
}

// newFlags = op(oldFlags) on the context's slot, inserting it (op applied to no flags) when absent.
template <typename Op>
static void SelCtxModify(const void* ctx, Op op)
{
	const uint64_t key = SelCtxKey(ctx);
	if (!key) return;
	for (int i = 0; i < kSelCtxSlots; i++) {
		uint64_t old = s_selCtx[i].load(std::memory_order_acquire);
		while ((old & kSelCtxKeyMask) == key) {
			const uint64_t nw = key | (op(old & ~kSelCtxKeyMask) & ~kSelCtxKeyMask);
			if (nw == old) return;   // nothing changes: no write (DirectFlip checks run every frame)
			if (s_selCtx[i].compare_exchange_weak(old, nw, std::memory_order_acq_rel, std::memory_order_acquire))
				return;
		}
	}
	const uint64_t fresh = key | (op(0ull) & ~kSelCtxKeyMask);
	const int start = (int)((key >> 4) & (uint64_t)(kSelCtxSlots - 1));
	for (int k = 0; k < kSelCtxSlots; k++) {
		const int i = (start + k) & (kSelCtxSlots - 1);
		uint64_t expected = 0;
		if (s_selCtx[i].compare_exchange_strong(expected, fresh, std::memory_order_acq_rel, std::memory_order_acquire))
			return;
	}
	s_selCtx[start].store(fresh, std::memory_order_release);
}

static void SelCtxMarkProtectedPending(const void* ctx)
{
	SelCtxModify(ctx, [](uint64_t f) { return f | kSelCtxPending; });
}

void SelectiveCtxEndPresent(void* context)
{
	SelCtxModify(context, [](uint64_t f) {
		return (f & ~(kSelCtxPending | kSelCtxProtected)) | ((f & kSelCtxPending) != 0 ? kSelCtxProtected : 0ull);
	});
}

bool SelectiveCtxLastPresentProtected(void* context)
{
	uint64_t f = 0;
	return SelCtxRead(context, &f) && (f & kSelCtxProtected) != 0;
}

void SelectiveCtxStoreDecision(void* context, bool refuse)
{
	SelCtxModify(context, [refuse](uint64_t f) {
		return (f & ~kSelCtxDecRefuse) | kSelCtxDecValid | (refuse ? kSelCtxDecRefuse : 0ull);
	});
}

bool SelectiveCtxCachedDecision(void* context, bool* refuse)
{
	uint64_t f = 0;
	if (!SelCtxRead(context, &f) || (f & kSelCtxDecValid) == 0) return false;
	if (refuse) *refuse = (f & kSelCtxDecRefuse) != 0;
	return true;
}

bool HookSelectiveIFlipActive() { return g_selectiveIFlipActiveState.load(std::memory_order_acquire); }
void HookSetSelectiveIFlipActive(bool on)
{
	// A change starts the per-context state over (nothing learnt under the other mode carries across).
	if (g_selectiveIFlipActiveState.exchange(on, std::memory_order_acq_rel) != on) SelCtxClear();
}

// ApplyLUTDirect call counter: the liveness clock for twin routing (a present per monitor per
// composed frame). Wraps after ~10^19 calls — never.
static unsigned long long g_presentSerial = 0;

static int FindCacheIndex(void* context) {
	for (int i = 0; i < g_numContextPosCache; i++)
		if (g_contextPosCache[i].context == context) return i;
	return -1;
}

static void EvictContextLocked(int cacheIndex) {
	for (int i = cacheIndex; i + 1 < g_numContextPosCache; i++)
		g_contextPosCache[i] = g_contextPosCache[i + 1];
	if (g_numContextPosCache > 0) g_numContextPosCache--;
}

static void EvictContext(int cacheIndex) {
	AcquireSRWLockExclusive(&g_contextPosCacheLock);
	EvictContextLocked(cacheIndex);
	ReleaseSRWLockExclusive(&g_contextPosCacheLock);
}

void CacheContextPositionEx(void* context, int left, int top, int method) {
	void* evictedCtx = NULL;
	unsigned long long evictedSerial = 0;
	AcquireSRWLockExclusive(&g_contextPosCacheLock);
	int i = FindCacheIndex(context);
	if (i >= 0) {
		g_contextPosCache[i].left = left;
		g_contextPosCache[i].top = top;
		if (method != CTXPOS_UNKNOWN) g_contextPosCache[i].method = method;
		g_contextPosCache[i].placedTick = GetTickCount64();
		ReleaseSRWLockExclusive(&g_contextPosCacheLock);
		return;
	}
	if (g_numContextPosCache >= 16) {
		int victim = 0;
		for (int k = 1; k < g_numContextPosCache; k++)
			if (g_contextPosCache[k].lastPresentSerial < g_contextPosCache[victim].lastPresentSerial) victim = k;
		evictedCtx = g_contextPosCache[victim].context;
		evictedSerial = g_contextPosCache[victim].lastPresentSerial;
		EvictContextLocked(victim);
	}
	if (g_numContextPosCache < 16) {
		ContextPositionCache e = {};
		e.context = context;
		e.left = left;
		e.top = top;
		e.method = method;
		e.firstSeenSerial = e.lastPresentSerial = g_presentSerial;
		e.placedTick = GetTickCount64();
		g_contextPosCache[g_numContextPosCache++] = e;
	}
	ReleaseSRWLockExclusive(&g_contextPosCacheLock);
	if (evictedCtx) {
		char msg[128];
		snprintf(msg, sizeof(msg), "context cache full: evicting ctx %p (silent since present %llu)",
			evictedCtx, evictedSerial);
		log_to_file(msg);
	}
}

// A per-panel correction must not run on a position that was a coin toss. CTXPOS_ORDER is
// first-present order among indistinguishable twins, re-rolled on every injection, and
// CTXPOS_PROVISIONAL is explicitly a replacement guess — a FALD fit applied to the wrong panel is
// worse than no FALD, because it pre-distorts for the other panel's LEDs. The .cube path tolerates
// this risk today; the correction does not get to.
static bool FaldRoutingTrusted(void* context) {
	// Before 25H2 the context carries its own monitor position (GetMonitorPositionFromContext reads its DeviceClipBox):
	// there is no twin guess to refuse. The cache there is only a by-product of ApplyLUT (filled once per context, never
	// refreshed by a present), so a context it missed or evicted must not lose its FALD layer or standing MHC stage.
	if (!isWindows11_25h2) return true;
	const int ci = FindCacheIndex(context);
	if (ci < 0) return false;
	const int method = g_contextPosCache[ci].method;
	return method != CTXPOS_UNKNOWN && method != CTXPOS_ORDER && method != CTXPOS_PROVISIONAL;
}

void ResetContextRouting() {
	AcquireSRWLockExclusive(&g_contextPosCacheLock);
	g_numContextPosCache = 0;
	s_numCachedContexts = 0;
	ReleaseSRWLockExclusive(&g_contextPosCacheLock);
	SelCtxClear();   // topology change: DWM recreates its contexts; each re-learns from its next present
}

void CacheContextPosition(void* context, int left, int top) {
	CacheContextPositionEx(context, left, top, CTXPOS_UNKNOWN);
}

// ---------------------------------------------------------------------------
// Twin-panel routing persistence (25H2) — see DWM_HOOK_ROUTING_FILE_A in dwm_hook_config.h.
// Two identical panels are only told apart by first-present order, re-rolled on every
// injection. The DLL records what it assigned; the next injection of the SAME dwm.exe reuses
// it (pins), and the host can rewrite the file (swap) after verifying through a meter.
// Everything here is plain C I/O on a tiny file — same cost class as log_to_file, and only
// touched when a context is seen for the first time after injection.
// ---------------------------------------------------------------------------
RoutingPin g_routingPins[16] = {};
int g_numRoutingPins = 0;
bool g_routingPinsValid = false;
bool g_routingConfirmed = false;

const char* CtxPosMethodName(int method) {
	switch (method) {
	case CTXPOS_UNIQUE: return "unique";
	case CTXPOS_BPC:    return "bpc";
	case CTXPOS_SCAN:   return "scan";
	case CTXPOS_PINNED: return "pinned";
	case CTXPOS_ORDER:  return "order";
	case CTXPOS_LEGACY: return "legacy";
	case CTXPOS_PROVISIONAL: return "provisional";
	case CTXPOS_REPLACED:    return "replaced";
	case CTXPOS_BEACON:      return "beacon";
	case CTXPOS_IDENTITY:    return "identity";
	default:            return "unknown";
	}
}

static const char* RoutingFilePath() {
	static char path[MAX_PATH] = {0};
	if (path[0] == '\0') {
#ifdef DLUT_HOOK_TESTING   // the hook's sources compiled into the test exe: never the real hook's folder
		char pattern[MAX_PATH] = {0};
		snprintf(pattern, sizeof(pattern), "%%TEMP%%\\DesktopLUT_hook_routing_test_%lu.dat", (unsigned long)GetCurrentProcessId());
		ExpandEnvironmentStringsA(pattern, path, sizeof(path));
#else
		char name[64] = {0};   // hook\DesktopLUT_hook_routing_<pid>.dat (shared/dwm_hook_paths.h)
		snprintf(name, sizeof(name), DWM_HOOK_ROUTING_NAME_FMT_A, (unsigned long)GetCurrentProcessId());
		DwmHookWritePathA(name, path, sizeof(path));
#endif
	}
	return path;
}

// Set when THIS injection had to order-match a context (a fresh roll); only then may the
// DLL lower the host's meter-verified `confirmed` flag (F3: any other first-encounter —
// a fullscreen swapchain, a monitor wake — must preserve what the host wrote).
static bool g_routingRolled = false;

static int ReadConfirmedFromFile() {
	FILE* f = NULL;
	if (fopen_s(&f, RoutingFilePath(), "r") != 0 || !f) return 0;
	int confirmed = 0;
	char line[256];
	while (fgets(line, sizeof(line), f)) {
		int v = 0;
		if (sscanf_s(line, "confirmed %d", &v) == 1) { confirmed = v; break; }
	}
	fclose(f);
	return confirmed;
}

// This dwm.exe's identity: pid + creation time. Context pointers are only meaningful inside
// one DWM process lifetime, so pins from a previous DWM are ignored.
static void DwmSessionKey(DWORD& pid, DWORD& high, DWORD& low) {
	pid = GetCurrentProcessId();
	FILETIME c = {}, e = {}, k = {}, u = {};
	if (GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u)) {
		high = c.dwHighDateTime;
		low = c.dwLowDateTime;
	} else {
		high = low = 0;
	}
}

void LoadRoutingPins() {
	g_numRoutingPins = 0;
	g_routingPinsValid = false;
	g_routingConfirmed = false;
	g_routingRolled = false;
	FILE* f = NULL;
	if (fopen_s(&f, RoutingFilePath(), "r") != 0 || !f) {
		log_to_file("routing: no persisted state (first injection for this dwm.exe, or cleared)");
		return;
	}
	DWORD myPid = 0, myHigh = 0, myLow = 0;
	DwmSessionKey(myPid, myHigh, myLow);
	bool sessionOk = false;
	int monLines = 0, monMatched = 0, confirmed = 0, version = 0, provisionalSkipped = 0;
	char line[256];
	while (fgets(line, sizeof(line), f)) {
		unsigned long pid = 0, high = 0, low = 0;
		int l = 0, t = 0, w = 0, h = 0, bpc = 0;
		unsigned long long ptr = 0;
		char method[16] = {0};
		if (sscanf_s(line, DWM_HOOK_ROUTING_MAGIC " %d", &version) == 1) continue;
		if (sscanf_s(line, "session %lu %lu %lu", &pid, &high, &low) == 3) {
			sessionOk = (pid == myPid && high == myHigh && low == myLow);
			continue;
		}
		if (sscanf_s(line, "mon %d %d %d %d %d", &l, &t, &w, &h, &bpc) == 5) {
			monLines++;
			for (int m = 0; m < g_numMonitorHdrStates; m++) {
				const MonitorHdrState& ms = g_monitorHdrStates[m];
				if (ms.left == l && ms.top == t && (int)ms.width == w && (int)ms.height == h && (int)ms.bpc == bpc) {
					monMatched++;
					break;
				}
			}
			continue;
		}
		if (sscanf_s(line, "confirmed %d", &confirmed) == 1) continue;
		if (sscanf_s(line, "ctx %llx %d %d %15s", &ptr, &l, &t, method, (unsigned)_countof(method)) >= 3) {
			// A provisional entry was a GUESS that had not been settled by liveness evidence
			// when the file was last written; it must not become a pin (the next injection
			// re-derives it — a dead twin never presents, so the vacant position is the free one).
			if (strcmp(method, "provisional") == 0) { provisionalSkipped++; continue; }
			if (g_numRoutingPins < 16)
				g_routingPins[g_numRoutingPins++] = { (void*)(uintptr_t)ptr, l, t };
			continue;
		}
	}
	fclose(f);
	// Two pins on one position cannot both be right (the 2026-09-06 file: a replacement context
	// blind-assigned onto a position already held, then persisted as a pin — both panels rendered
	// monitor 0's LUT on every re-injection). Nothing says which is right: drop every pin at a
	// shared position and let them re-resolve; the rest stay honoured.
	int dropped = 0;
	for (int i = 0; i < g_numRoutingPins; i++) {
		bool dup = false;
		for (int j = 0; j < g_numRoutingPins; j++)
			if (j != i && g_routingPins[j].left == g_routingPins[i].left && g_routingPins[j].top == g_routingPins[i].top) { dup = true; break; }
		if (dup) g_routingPins[i].context = NULL;
	}
	{
		int w = 0;
		for (int i = 0; i < g_numRoutingPins; i++) {
			if (g_routingPins[i].context) g_routingPins[w++] = g_routingPins[i];
			else dropped++;
		}
		g_numRoutingPins = w;
	}
	if (dropped > 0 || provisionalSkipped > 0) {
		char dmsg[160];
		snprintf(dmsg, sizeof(dmsg), "routing: %d pin(s) dropped (shared a position), %d provisional entr%s not pinned",
			dropped, provisionalSkipped, provisionalSkipped == 1 ? "y" : "ies");
		log_to_file(dmsg);
	}
	bool topologyOk = (monLines == g_numMonitorHdrStates) && (monMatched == monLines);
	g_routingPinsValid = sessionOk && topologyOk && g_numRoutingPins > 0;
	g_routingConfirmed = g_routingPinsValid && confirmed != 0;
	char msg[256];
	snprintf(msg, sizeof(msg), "routing: persisted state %s (session %s, topology %s, %d pins, confirmed=%d)",
		g_routingPinsValid ? "HONOURED" : "ignored", sessionOk ? "match" : "MISMATCH",
		topologyOk ? "match" : "MISMATCH", g_numRoutingPins, confirmed);
	log_to_file(msg);
	if (!g_routingPinsValid) g_numRoutingPins = 0;
}

// Async routing-state persistence: offloads fopen/fprintf from DWM's Present thread to HostMonitorThreadBody.
static SRWLOCK s_routingSaveLock = SRWLOCK_INIT;
static HANDLE s_routingSaveEvent = NULL;
struct RoutingSaveSnapshot {
	bool pending = false;
	bool refreshConfirmed = false;
	bool rolled = false;
	bool confirmed = false;
	bool pinsValid = false;
	int numMons = 0;
	MonitorHdrState mons[16] = {};
	int numCtx = 0;
	ContextPositionCache ctx[16] = {};
	int numPins = 0;
	RoutingPin pins[16] = {};
};
static RoutingSaveSnapshot s_routingSnap;

void SetRoutingSaveEvent(HANDLE h) {
	AcquireSRWLockExclusive(&s_routingSaveLock);
	s_routingSaveEvent = h;
	ReleaseSRWLockExclusive(&s_routingSaveLock);
}

static void WriteRoutingSnapshot(const RoutingSaveSnapshot& snap) {
	bool confirmed = snap.confirmed;
	if (snap.refreshConfirmed) {
		if (snap.rolled) confirmed = false;
		else confirmed = (ReadConfirmedFromFile() != 0);
	}
	FILE* f = NULL;
	if (fopen_s(&f, RoutingFilePath(), "w") != 0 || !f) {
		log_to_file("routing: WARNING cannot write the routing state file");
		return;
	}
	DWORD pid = 0, high = 0, low = 0;
	DwmSessionKey(pid, high, low);
	fprintf(f, "%s 1\n", DWM_HOOK_ROUTING_MAGIC);
	fprintf(f, "session %lu %lu %lu\n", (unsigned long)pid, (unsigned long)high, (unsigned long)low);
	for (int m = 0; m < snap.numMons; m++) {
		const MonitorHdrState& ms = snap.mons[m];
		fprintf(f, "mon %d %d %u %u %u\n", ms.left, ms.top, ms.width, ms.height, ms.bpc);
	}
	fprintf(f, "confirmed %d\n", confirmed ? 1 : 0);
	int written = 0;
	for (int c = 0; c < snap.numCtx && written < 16; c++) {
		const ContextPositionCache& e = snap.ctx[c];
		if (e.left == INT_MIN) continue;
		fprintf(f, "ctx %llx %d %d %s\n", (unsigned long long)(uintptr_t)e.context, e.left, e.top,
			CtxPosMethodName(e.method));
		written++;
	}
	if (snap.pinsValid) {
		for (int p = 0; p < snap.numPins && written < 16; p++) {
			bool seen = false, positionTaken = false;
			for (int c = 0; c < snap.numCtx; c++) {
				if (snap.ctx[c].context == snap.pins[p].context) { seen = true; break; }
				if (!snap.ctx[c].provisional && snap.ctx[c].left == snap.pins[p].left &&
				    snap.ctx[c].top == snap.pins[p].top) positionTaken = true;
			}
			if (seen || positionTaken) continue;
			fprintf(f, "ctx %llx %d %d %s\n", (unsigned long long)(uintptr_t)snap.pins[p].context,
				snap.pins[p].left, snap.pins[p].top, CtxPosMethodName(CTXPOS_PINNED));
			written++;
		}
	}
	fclose(f);
}

void FlushPendingRoutingSave() {
	RoutingSaveSnapshot local;
	AcquireSRWLockExclusive(&s_routingSaveLock);
	if (s_routingSnap.pending) {
		local = s_routingSnap;
		s_routingSnap.pending = false;
	}
	ReleaseSRWLockExclusive(&s_routingSaveLock);
	if (local.pending) WriteRoutingSnapshot(local);
}

static void RequestAsyncRoutingSave(bool refreshConfirmed, const MonitorHdrState* mons, int numMons) {
	HANDLE evt = NULL;
	// Lock order: g_hookStateLock (shared) -> s_routingSaveLock (exclusive). Never inverted.
	AcquireSRWLockShared(&g_hookStateLock);
	AcquireSRWLockExclusive(&s_routingSaveLock);
	s_routingSnap.pending = true;
	s_routingSnap.refreshConfirmed = refreshConfirmed;
	s_routingSnap.rolled = g_routingRolled;
	s_routingSnap.confirmed = g_routingConfirmed;
	s_routingSnap.pinsValid = g_routingPinsValid;
	s_routingSnap.numMons = (numMons >= 0 && numMons <= 16) ? numMons : 0;
	if (s_routingSnap.numMons > 0 && mons)
		memcpy(s_routingSnap.mons, mons, (size_t)s_routingSnap.numMons * sizeof(MonitorHdrState));
	s_routingSnap.numCtx = (g_numContextPosCache >= 0 && g_numContextPosCache <= 16) ? g_numContextPosCache : 0;
	if (s_routingSnap.numCtx > 0)
		memcpy(s_routingSnap.ctx, g_contextPosCache, (size_t)s_routingSnap.numCtx * sizeof(ContextPositionCache));
	s_routingSnap.numPins = (g_numRoutingPins >= 0 && g_numRoutingPins <= 16) ? g_numRoutingPins : 0;
	if (s_routingSnap.numPins > 0)
		memcpy(s_routingSnap.pins, g_routingPins, (size_t)s_routingSnap.numPins * sizeof(RoutingPin));
	evt = s_routingSaveEvent;
	ReleaseSRWLockExclusive(&s_routingSaveLock);
	ReleaseSRWLockShared(&g_hookStateLock);
	if (evt) {
		SetEvent(evt);
	} else {
		FlushPendingRoutingSave();
	}
}

// NOTE (2026-09-04, HW-probed on 25H2 build 26200): a guarded value scan of each overlay context
// (ctx+0..0xA000 and *(void**)ctx+0..0x9000) for the candidate monitors' desktop rects found ONLY
// device-space rects (0,0,3840,2160) in BOTH twin contexts and never the second panel's
// (-3840,485,...) rect; ctx+0x7698 (the documented 25H2 DeviceClipBox) read (0,1,0,3840)/(0,1,0,0).
// There is no monitor identity to read from the context object on 25H2 — hence the persisted
// pins above + the host's meter-verified swap, instead of another struct offset.

static bool LookupContextPosition(void* context, int& left, int& top) {
	AcquireSRWLockShared(&g_contextPosCacheLock);
	bool found = false;
	for (int i = 0; i < g_numContextPosCache; i++) {
		if (g_contextPosCache[i].context == context) {
			left = g_contextPosCache[i].left;
			top = g_contextPosCache[i].top;
			found = true;
			break;
		}
	}
	ReleaseSRWLockShared(&g_contextPosCacheLock);
	return found;
}

bool TryLookupContextPosition(void* context, int& left, int& top) {
	if (!TryAcquireSRWLockShared(&g_contextPosCacheLock)) return false;
	bool found = false;
	for (int i = 0; i < g_numContextPosCache; i++) {
		if (g_contextPosCache[i].context == context) {
			left = g_contextPosCache[i].left;
			top = g_contextPosCache[i].top;
			found = (left != INT_MIN);
			break;
		}
	}
	ReleaseSRWLockShared(&g_contextPosCacheLock);
	return found;
}

int TryLookupContextPositionEx(void* context, int& left, int& top, int& method, bool* routingConfirmed) {
	method = CTXPOS_UNKNOWN;
	if (routingConfirmed) *routingConfirmed = false;
	if (!TryAcquireSRWLockShared(&g_contextPosCacheLock)) return CTXLOOKUP_CONTENDED;
	int result = CTXLOOKUP_UNKNOWN;
	for (int i = 0; i < g_numContextPosCache; i++) {
		if (g_contextPosCache[i].context == context) {
			if (g_contextPosCache[i].left != INT_MIN) {   // INT_MIN: a sentinel entry, the position is not known
				left = g_contextPosCache[i].left;
				top = g_contextPosCache[i].top;
				method = g_contextPosCache[i].method;
				result = CTXLOOKUP_FOUND;
			}
			break;
		}
	}
	if (routingConfirmed) *routingConfirmed = g_routingConfirmed;
	ReleaseSRWLockShared(&g_contextPosCacheLock);
	return result;
}

// Extract monitor desktop position from COverlayContext
void GetMonitorPositionFromContext(void* context, int& left, int& top)
{
	__try
	{
		if (isWindows11_25h2)
		{
			// 25H2: Use cached position from swapchain GetContainingOutput (set in ApplyLUT)
			if (LookupContextPosition(context, left, top))
				return;
			// Fallback if not yet cached
			left = 0;
			top = 0;
		}
		else if (isWindows11_24h2)
		{
			float* rect = (float*)((unsigned char*)*(void**)context + COverlayContext_DeviceClipBox_offset_w11_24h2);
			left = (int)rect[2];
			top = (int)rect[3];
		}
		else if (isWindows11)
		{
			float* rect = (float*)((unsigned char*)*(void**)context + COverlayContext_DeviceClipBox_offset_w11);
			left = (int)rect[0];
			top = (int)rect[1];
		}
		else
		{
			int* rect = (int*)((unsigned char*)context + COverlayContext_DeviceClipBox_offset);
			left = rect[0];
			top = rect[1];
		}
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		left = 0;
		top = 0;
		LOG_ONLY_ONCE("SEH exception in GetMonitorPositionFromContext — defaulting to (0,0)");
	}
}

// A present of this overlay context went past RenderLUT (protected content, an unreadable swap chain / back buffer, the
// diagnostic no-draw level, an exception before the copies): its dirty rects never reached the clean copies fed from
// them — the FALD layer's and the dynamic-peak source — so those copies are stale. Marks the context's own monitor when
// its position is known (the 25H2 routing cache, or the pre-25H2 clip box); an unresolved 25H2 context marks every
// monitor (a wrong guess would leave a stale copy in use — the costlier mistake).
void MarkContextCopiesStale(void* context)
{
	int left = 0, top = 0;
	if (isWindows11_25h2) {
		if (!LookupContextPosition(context, left, top)) { FaldMarkAllStale(); PeakSourceMarkAllStale(); return; }
	} else {
		GetMonitorPositionFromContext(context, left, top);
	}
	FaldMarkStale(left, top);
	PeakSourceMarkStale(left, top);
}

void RecordContextBypassTelemetry(void* context, uint32_t dxgiFmt, uint32_t bypassFlags)
{
	// CP3 S2: this present was protected content; SelectiveCtxEndPresent (the Present hook) commits it, and the
	// selective DirectFlip refusal then leaves the context its flip. Before any early return below.
	if ((bypassFlags & DWM_HOOK_BYPASS_PROTECTED) != 0u && HookSelectiveIFlipActive())
		SelCtxMarkProtectedPending(context);
	int left = 0, top = 0;
	int routingMethod = CTXPOS_UNKNOWN;
	if (isWindows11_25h2) {
		if (!LookupContextPosition(context, left, top)) return;
		int ci = FindCacheIndex(context);
		if (ci >= 0) routingMethod = g_contextPosCache[ci].method;
	} else {
		GetMonitorPositionFromContext(context, left, top);
		routingMethod = CTXPOS_LEGACY;
	}
	MonitorHdrState monCopy = {};
	bool hasMon = false;
	AcquireSRWLockShared(&g_hookStateLock);
	for (int m = 0; m < g_numMonitorHdrStates; m++) {
		if (g_monitorHdrStates[m].left == left && g_monitorHdrStates[m].top == top) {
			monCopy = g_monitorHdrStates[m];
			hasMon = true;
			break;
		}
	}
	ReleaseSRWLockShared(&g_hookStateLock);
	RecordMonitorTelemetry(left, top, hasMon ? &monCopy : NULL,
		dxgiFmt, hasMon && monCopy.isHdr ? 1u : 0u, (uint32_t)routingMethod, bypassFlags, false, false);
}

// Draw `rect` of the back buffer from a source texture of texW x texH (UVs are rect / tex size).
// The quad of `rect` (screen and texture coordinates) into the vertex buffer and bound, without the draw: for a draw
// whose instance count the GPU decides (DrawInstancedIndirect: 4 vertices of the strip).
static void SetRectangleTex(struct tagRECT* rect, float bbW, float bbH, float texW, float texH)
{
	float width = bbW;
	float height = bbH;

	float screenLeft = rect->left / width;
	float screenTop = rect->top / height;
	float screenRight = rect->right / width;
	float screenBottom = rect->bottom / height;

	float left = screenLeft * 2 - 1;
	float top = screenTop * -2 + 1;
	float right = screenRight * 2 - 1;
	float bottom = screenBottom * -2 + 1;

	float texLeft = rect->left / texW;
	float texTop = rect->top / texH;
	float texRight = rect->right / texW;
	float texBottom = rect->bottom / texH;

	float vertexData[] = {
		left, bottom, texLeft, texBottom,
		left, top, texLeft, texTop,
		right, bottom, texRight, texBottom,
		right, top, texRight, texTop
	};

	D3D11_MAPPED_SUBRESOURCE resource;
	EXECUTE_WITH_LOG(deviceContext->Map(vertexBuffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &resource))
	memcpy(resource.pData, vertexData, stride * numVerts);
	deviceContext->Unmap(vertexBuffer, 0);

	deviceContext->IASetVertexBuffers(0, 1, &vertexBuffer, &stride, &offset);
}

static void DrawRectangleTex(struct tagRECT* rect, float bbW, float bbH, float texW, float texH)
{
	deviceContext->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
	SetRectangleTex(rect, bbW, bbH, texW, texH);
	deviceContext->Draw(numVerts, 0);
}

// Count non-empty rects and detect whether any single rect already covers the entire back buffer.
static int AnalyzeDirtyRects(const struct tagRECT* rects, int numRects, LONG maxW, LONG maxH, bool& coversFull)
{
	coversFull = false;
	int valid = 0;
	for (int i = 0; i < numRects; i++) {
		const LONG l = rects[i].left > 0 ? rects[i].left : 0;
		const LONG t = rects[i].top > 0 ? rects[i].top : 0;
		const LONG r = rects[i].right < maxW ? rects[i].right : maxW;
		const LONG b = rects[i].bottom < maxH ? rects[i].bottom : maxH;
		if (r <= l || b <= t) continue;
		valid++;
		if (l == 0 && t == 0 && r == maxW && b == maxH) coversFull = true;
	}
	return valid;
}

// Pack up to HOOK_MAX_BATCH_RECTS quads (6 vertices per rect, TRIANGLELIST) into one Map(WRITE_DISCARD).
// Returns number of vertices uploaded.
static UINT UploadRectBatch(const struct tagRECT* rects, int numRects, int& cursor,
                            float bbW, float bbH, float texW, float texH)
{
	float verts[HOOK_MAX_BATCH_RECTS * 6 * 4];
	int quads = 0;
	const LONG maxW = (LONG)bbW, maxH = (LONG)bbH;
	while (cursor < numRects && quads < HOOK_MAX_BATCH_RECTS) {
		const struct tagRECT& rc = rects[cursor++];
		const LONG l = rc.left > 0 ? rc.left : 0;
		const LONG t = rc.top > 0 ? rc.top : 0;
		const LONG r = rc.right < maxW ? rc.right : maxW;
		const LONG b = rc.bottom < maxH ? rc.bottom : maxH;
		if (r <= l || b <= t) continue;

		const float left   = (l / bbW) * 2.0f - 1.0f;
		const float top    = (t / bbH) * -2.0f + 1.0f;
		const float right  = (r / bbW) * 2.0f - 1.0f;
		const float bottom = (b / bbH) * -2.0f + 1.0f;

		const float texLeft   = l / texW;
		const float texTop    = t / texH;
		const float texRight  = r / texW;
		const float texBottom = b / texH;

		float* v = verts + (size_t)quads * 24u;
		// Triangle 1: BL, TL, BR
		v[0]  = left;  v[1]  = bottom; v[2]  = texLeft;  v[3]  = texBottom;
		v[4]  = left;  v[5]  = top;    v[6]  = texLeft;  v[7]  = texTop;
		v[8]  = right; v[9]  = bottom; v[10] = texRight; v[11] = texBottom;
		// Triangle 2: TL, TR, BR
		v[12] = left;  v[13] = top;    v[14] = texLeft;  v[15] = texTop;
		v[16] = right; v[17] = top;    v[18] = texRight; v[19] = texTop;
		v[20] = right; v[21] = bottom; v[22] = texRight; v[23] = texBottom;
		quads++;
	}
	if (quads == 0) return 0;
	const UINT vertCount = (UINT)(quads * 6);
	D3D11_MAPPED_SUBRESOURCE resource;
	EXECUTE_WITH_LOG(deviceContext->Map(vertexBuffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &resource))
	memcpy(resource.pData, verts, (size_t)vertCount * stride);
	deviceContext->Unmap(vertexBuffer, 0);
	deviceContext->IASetVertexBuffers(0, 1, &vertexBuffer, &stride, &offset);
	deviceContext->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	return vertCount;
}

static void DrawRectsBatched(const struct tagRECT* rects, int numRects,
                             float bbW, float bbH, float texW, float texH)
{
	int cursor = 0;
	while (cursor < numRects) {
		const UINT vc = UploadRectBatch(rects, numRects, cursor, bbW, bbH, texW, texH);
		if (vc > 0) deviceContext->Draw(vc, 0);
	}
}

void UninitializeStuff();  // Forward declaration for error cleanup

// The apply paths initialise on their first present, ONCE per injection. A failed InitializeStuff has already run
// UninitializeStuff: the device is gone and so are the cubes parsed at attach and the FALD panel files (their staging
// folder is deleted right after injection: there is nothing to read them from again). So a later attempt could at best
// "succeed" into a pass without the monitors' cubes - a wrong picture reported as a working hook - and every attempt is a
// blocking call inside DWM's present. No retry here: the pass stays off, every apply path returns "not applied", the log
// says so once, and HookRenderInitFailed() tells dllmain.cpp; the host's watchdog re-injection (bounded, then its
// fall-back to the overlay) is the retry, with a freshly staged set.
static bool s_initFailed = false;
// The FALD layer's shaders (hook_fald.cpp compiles them from source, about a second) are asked for once per injection, by
// the first present of a monitor that needs the layer - not by InitializeStuff, where every hook user paid for them.
static bool s_faldInitTried = false;
static int s_initAttempts = 0;

bool HookRenderInitFailed() { return s_initFailed; }
#ifdef DLUT_HOOK_TESTING
int HookTestInitAttempts() { return s_initAttempts; }
void HookTestResetInitState() { s_initFailed = false; s_initAttempts = 0; }
// The standing MHC stages' block is the test's own memory (never the host's named section); NULL takes it away again.
void HookTestSetMhcStandingBlock(DwmHookMhcStanding* block) {
	s_standView = block;
	s_standMap = NULL;
	if (!block) g_mhcStandingWantGen.store(0, std::memory_order_release);   // (the next present's sync turns every slot off)
}
#endif

void InitializeStuff(ID3D11Device* inputDevice);

// True when the pass's resources exist (created now if this is the injection's first present with a device).
static bool HookEnsureInitialized(ID3D11Device* dev)
{
	if (device && deviceContext) return true;
	if (s_initFailed || !dev) return false;
	s_initAttempts++;
	InitializeStuff(dev);
	if (device && deviceContext) return true;
	s_initFailed = true;
	log_to_file("ERROR: the hook's rendering resources could not be created - LUT / tone map / FALD are OFF until the next injection (see the lines above)");
	return false;
}

void ReleaseMhcPreviewMapping() {
	if (s_mhcView) { UnmapViewOfFile(s_mhcView); s_mhcView = NULL; }
	if (s_mhcMap) { CloseHandle(s_mhcMap); s_mhcMap = NULL; }
	if (s_standView) { UnmapViewOfFile(s_standView); s_standView = NULL; }
	if (s_standMap) { CloseHandle(s_standMap); s_standMap = NULL; }
}

static void ReleaseMhcPreview() {
	AcquireSRWLockExclusive(&s_mhcStageLock);
	RELEASE_IF_NOT_NULL(s_mhcSRV)
	RELEASE_IF_NOT_NULL(s_mhcTex)
	RELEASE_IF_NOT_NULL(s_mhcCB)
	s_mhc.on = false;
	s_mhcHaveGen.store(0, std::memory_order_release);   // re-synced from the block on the next present (a re-initialised device starts empty)
	for (int i = 0; i < MAX_DWM_HOOK_MONITORS; i++) {
		RELEASE_IF_NOT_NULL(s_stand[i].srv)
		RELEASE_IF_NOT_NULL(s_stand[i].tex)
		RELEASE_IF_NOT_NULL(s_stand[i].cb)
		s_stand[i] = {};
	}
	s_standHaveGen.store(0, std::memory_order_release);
	ReleaseSRWLockExclusive(&s_mhcStageLock);
}

struct MhcSrwExclusiveGuard {
	SRWLOCK* lock;
	explicit MhcSrwExclusiveGuard(SRWLOCK* l) : lock(l) { AcquireSRWLockExclusive(lock); }
	~MhcSrwExclusiveGuard() { ReleaseSRWLockExclusive(lock); }
};

// Picks up a new preview generation: copies the host's block (seqlock) and uploads its LUTs and matrix. The
// acknowledgement follows from RenderLUT once a present of the previewed monitor has drawn it.
// Cheap when nothing moved (one atomic load). Runs on DWM's device context inside the present, like the rest of RenderLUT.
// Never throws and never retries a failed generation (no per-present work or logging on a persistent failure): the
// preview stays off and unacknowledged until the host publishes a new generation, and the host does not start (or
// reports) an edit the hook does not acknowledge.
static void MhcPreviewSync() {
	const unsigned int want = g_mhcPreviewWantGen.load(std::memory_order_acquire);
	if (want == s_mhcHaveGen.load(std::memory_order_acquire)) return;
	if (!device || !deviceContext) return;   // a failed InitializeStuff: nothing to upload to
	MhcSrwExclusiveGuard guard(&s_mhcStageLock);
	if (want == s_mhcHaveGen.load(std::memory_order_relaxed)) return;
	if (want == 0) {
		if (s_mhc.on) log_to_file("live edit preview: off");
		s_mhc.on = false;
		s_mhcHaveGen.store(0, std::memory_order_release);
		return;
	}
	if (!s_mhcView) {
		const unsigned long long now = GetTickCount64();
		if (now < s_mhcNextOpenTick) return;
		s_mhcNextOpenTick = now + 1000;
		s_mhcMap = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, DWM_HOOK_MHC_PREVIEW_NAME);
		if (!s_mhcMap) return;
		s_mhcView = (DwmHookMhcPreview*)MapViewOfFile(s_mhcMap, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0,
		                                              sizeof(DwmHookMhcPreview));
		if (!s_mhcView) { CloseHandle(s_mhcMap); s_mhcMap = NULL; return; }
	}
	const uint32_t v1 = *reinterpret_cast<const volatile uint32_t*>(&s_mhcView->version);
	if (v1 & 1) return;   // the host is writing: next present
	std::atomic_thread_fence(std::memory_order_acquire);
	memcpy(&s_mhcCopy, (const void*)s_mhcView, offsetof(DwmHookMhcPreview, ackGen));
	std::atomic_thread_fence(std::memory_order_acq_rel);
	if (*reinterpret_cast<const volatile uint32_t*>(&s_mhcView->version) != v1) return;
	if (s_mhcCopy.magic != DWM_HOOK_MHC_PREVIEW_MAGIC || s_mhcCopy.gen != want) return;   // block not written yet

	// Settled either way (applied or refused once): s_mhcHaveGen is published AFTER resources and s_mhc are updated.
	auto refuse = [want](const char* why) {
		s_mhc.on = false;
		s_mhcHaveGen.store(want, std::memory_order_release);
		char msg[160];
		snprintf(msg, sizeof(msg), "live edit preview: generation %u refused (%s)", want, why);
		log_to_file(msg);
	};
	const int n = (int)s_mhcCopy.lutSize;
	if (n < 2 || n > DWM_HOOK_MHC_PREVIEW_LUT_MAX) { refuse("LUT size"); return; }
	for (int ch = 0; ch < 3; ch++)
		for (int j = 0; j < n; j++)
			if (!std::isfinite(s_mhcCopy.lut[ch][j])) { refuse("LUT value"); return; }
	for (int i = 0; i < 9; i++)
		if (!std::isfinite(s_mhcCopy.matrix[i])) { refuse("matrix value"); return; }

	if (!s_mhcTex || !s_mhcSRV || !s_mhcCB) {
		RELEASE_IF_NOT_NULL(s_mhcSRV)
		RELEASE_IF_NOT_NULL(s_mhcTex)
		RELEASE_IF_NOT_NULL(s_mhcCB)
		D3D11_TEXTURE2D_DESC td = {};
		td.Width = DWM_HOOK_MHC_PREVIEW_LUT_MAX;
		td.Height = 3;
		td.MipLevels = 1;
		td.ArraySize = 1;
		td.Format = DXGI_FORMAT_R32_FLOAT;
		td.SampleDesc.Count = 1;
		td.Usage = D3D11_USAGE_DYNAMIC;
		td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		td.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		D3D11_BUFFER_DESC cbd = {};
		cbd.ByteWidth = 48;   // 3 x float4 (MhcPreview in hook_shader.h)
		cbd.Usage = D3D11_USAGE_DYNAMIC;
		cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
		cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		if (FAILED(device->CreateTexture2D(&td, NULL, &s_mhcTex)) ||
		    FAILED(device->CreateShaderResourceView((ID3D11Resource*)s_mhcTex, NULL, &s_mhcSRV)) ||
		    FAILED(device->CreateBuffer(&cbd, NULL, &s_mhcCB))) {
			RELEASE_IF_NOT_NULL(s_mhcSRV)
			RELEASE_IF_NOT_NULL(s_mhcTex)
			RELEASE_IF_NOT_NULL(s_mhcCB)
			refuse("resource creation");
			return;
		}
	}
	D3D11_MAPPED_SUBRESOURCE m;
	if (FAILED(deviceContext->Map((ID3D11Resource*)s_mhcTex, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
		refuse("texture map");
		return;
	}
	for (int ch = 0; ch < 3; ch++)
		memcpy((char*)m.pData + (size_t)ch * m.RowPitch, s_mhcCopy.lut[ch], (size_t)n * sizeof(float));
	deviceContext->Unmap((ID3D11Resource*)s_mhcTex, 0);
	struct { float rows[12]; } cb;
	static_assert(sizeof(cb) == 48, "the preview constant buffer must match ByteWidth=48");
	for (int row = 0; row < 3; row++) {
		for (int col = 0; col < 3; col++) cb.rows[row * 4 + col] = s_mhcCopy.matrix[row * 3 + col];
		cb.rows[row * 4 + 3] = 0.0f;
	}
	cb.rows[3] = 1.0f;          // on
	cb.rows[7] = (float)n;      // LUT entries
	if (FAILED(deviceContext->Map((ID3D11Resource*)s_mhcCB, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
		refuse("constant buffer map");
		return;
	}
	memcpy(m.pData, &cb, sizeof(cb));
	deviceContext->Unmap((ID3D11Resource*)s_mhcCB, 0);

	if (!s_mhc.on || s_mhc.left != s_mhcCopy.left || s_mhc.top != s_mhcCopy.top) {
		char msg[128];
		snprintf(msg, sizeof(msg), "live edit preview: on for (%d,%d) %s, %d entries", s_mhcCopy.left, s_mhcCopy.top,
		         s_mhcCopy.isHdr ? "HDR" : "SDR", n);
		log_to_file(msg);
	}
	s_mhc.on = true;
	s_mhc.left = s_mhcCopy.left;
	s_mhc.top = s_mhcCopy.top;
	s_mhc.hdr = s_mhcCopy.isHdr != 0;
	s_mhcHaveGen.store(want, std::memory_order_release);
}

// One standing entry onto its slot's texture and constant buffer (created on first use). False = refused (why).
static bool MhcStandingUpload(MhcStandSlot& s, const DwmHookMhcStandingEntry& e, const char** why) {
	const int n = (int)e.lutSize;
	if (n < 2 || n > DWM_HOOK_MHC_PREVIEW_LUT_MAX) { *why = "LUT size"; return false; }
	for (int ch = 0; ch < 3; ch++)
		for (int j = 0; j < n; j++)
			if (!std::isfinite(e.lut[ch][j])) { *why = "LUT value"; return false; }
	for (int i = 0; i < 9; i++)
		if (!std::isfinite(e.matrix[i])) { *why = "matrix value"; return false; }

	if (!s.tex || !s.srv || !s.cb) {
		RELEASE_IF_NOT_NULL(s.srv)
		RELEASE_IF_NOT_NULL(s.tex)
		RELEASE_IF_NOT_NULL(s.cb)
		D3D11_TEXTURE2D_DESC td = {};
		td.Width = DWM_HOOK_MHC_PREVIEW_LUT_MAX;
		td.Height = 3;
		td.MipLevels = 1;
		td.ArraySize = 1;
		td.Format = DXGI_FORMAT_R32_FLOAT;
		td.SampleDesc.Count = 1;
		td.Usage = D3D11_USAGE_DYNAMIC;
		td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		td.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		D3D11_BUFFER_DESC cbd = {};
		cbd.ByteWidth = 48;   // 3 x float4 (MhcPreview in hook_shader.h)
		cbd.Usage = D3D11_USAGE_DYNAMIC;
		cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
		cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		// Not EXECUTE_WITH_LOG (it throws): a refusal leaves this entry off and the pass as it was.
		if (FAILED(device->CreateTexture2D(&td, NULL, &s.tex)) ||
		    FAILED(device->CreateShaderResourceView((ID3D11Resource*)s.tex, NULL, &s.srv)) ||
		    FAILED(device->CreateBuffer(&cbd, NULL, &s.cb))) {
			RELEASE_IF_NOT_NULL(s.srv)
			RELEASE_IF_NOT_NULL(s.tex)
			RELEASE_IF_NOT_NULL(s.cb)
			*why = "resource creation";
			return false;
		}
	}
	D3D11_MAPPED_SUBRESOURCE m;
	if (FAILED(deviceContext->Map((ID3D11Resource*)s.tex, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
		*why = "texture map";
		return false;
	}
	for (int ch = 0; ch < 3; ch++)
		memcpy((char*)m.pData + (size_t)ch * m.RowPitch, e.lut[ch], (size_t)n * sizeof(float));
	deviceContext->Unmap((ID3D11Resource*)s.tex, 0);
	struct { float rows[12]; } cb;
	static_assert(sizeof(cb) == 48, "the MHC stage constant buffer must match ByteWidth=48");
	for (int row = 0; row < 3; row++) {
		for (int col = 0; col < 3; col++) cb.rows[row * 4 + col] = e.matrix[row * 3 + col];
		cb.rows[row * 4 + 3] = 0.0f;
	}
	cb.rows[3] = 1.0f;          // on
	cb.rows[7] = (float)n;      // LUT entries
	if (FAILED(deviceContext->Map((ID3D11Resource*)s.cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
		*why = "constant buffer map";
		return false;
	}
	memcpy(m.pData, &cb, sizeof(cb));
	deviceContext->Unmap((ID3D11Resource*)s.cb, 0);
	return true;
}

// Picks up a new standing-stage generation: copies the host's block (seqlock) and uploads the entries whose content
// moved. Same rules as MhcPreviewSync: one compare when nothing moved, DWM's device context, never throws, an entry
// refused once is not retried (no per-present work or logging), and the acknowledgement follows from RenderLUT once a
// present of that monitor has drawn the entry.
static void MhcStandingSync() {
	const unsigned int want = g_mhcStandingWantGen.load(std::memory_order_acquire);
	if (want == s_standHaveGen.load(std::memory_order_acquire)) return;
	if (!device || !deviceContext) return;   // a failed InitializeStuff: nothing to upload to
	MhcSrwExclusiveGuard guard(&s_mhcStageLock);
	if (want == s_standHaveGen.load(std::memory_order_relaxed)) return;
	if (want == 0) {
		bool any = false;
		for (int i = 0; i < MAX_DWM_HOOK_MONITORS; i++) {
			any = any || s_stand[i].on;
			s_stand[i].on = false;
			s_stand[i].contentGen = 0;
		}
		if (any) log_to_file("standing MHC stage: off");
		s_standHaveGen.store(0, std::memory_order_release);
		return;
	}
	if (!s_standView) {
		const unsigned long long now = GetTickCount64();
		if (now < s_standNextOpenTick) return;
		s_standNextOpenTick = now + 1000;
		s_standMap = OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, DWM_HOOK_MHC_STANDING_NAME);
		if (!s_standMap) return;
		s_standView = (DwmHookMhcStanding*)MapViewOfFile(s_standMap, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0,
		                                                sizeof(DwmHookMhcStanding));
		if (!s_standView) { CloseHandle(s_standMap); s_standMap = NULL; return; }
	}
	const uint32_t v1 = *reinterpret_cast<const volatile uint32_t*>(&s_standView->version);
	if (v1 & 1) return;   // the host is writing: next present
	std::atomic_thread_fence(std::memory_order_acquire);
	memcpy(&s_standCopy, (const void*)s_standView, offsetof(DwmHookMhcStanding, ackGen));
	std::atomic_thread_fence(std::memory_order_acq_rel);
	if (*reinterpret_cast<const volatile uint32_t*>(&s_standView->version) != v1) return;
	if (s_standCopy.magic != DWM_HOOK_MHC_STANDING_MAGIC || s_standCopy.gen != want) return;   // block not written yet

	for (int i = 0; i < MAX_DWM_HOOK_MONITORS; i++) {
		const DwmHookMhcStandingEntry& e = s_standCopy.entry[i];
		MhcStandSlot& s = s_stand[i];
		if (e.contentGen == 0) {
			if (s.on) {
				char msg[96];
				snprintf(msg, sizeof(msg), "standing MHC stage: off for (%d,%d)", s.left, s.top);
				log_to_file(msg);
			}
			s.on = false;
			s.contentGen = 0;
			continue;
		}
		if (s.on && s.contentGen == e.contentGen) continue;   // unchanged
		if (s.refusedGen == e.contentGen) continue;           // refused once already
		const char* why = "";
		if (!MhcStandingUpload(s, e, &why)) {
			s.on = false;
			s.contentGen = 0;
			s.refusedGen = e.contentGen;
			char msg[160];
			snprintf(msg, sizeof(msg), "standing MHC stage: entry %d content %u refused (%s)", i, e.contentGen, why);
			log_to_file(msg);
			continue;
		}
		if (!s.on || s.left != e.left || s.top != e.top || s.hdr != (e.isHdr != 0)) {
			char msg[128];
			snprintf(msg, sizeof(msg), "standing MHC stage: on for (%d,%d) %s, %d entries", e.left, e.top,
			         e.isHdr ? "HDR" : "SDR", (int)e.lutSize);
			log_to_file(msg);
		}
		s.on = true;
		s.left = e.left;
		s.top = e.top;
		s.hdr = e.isHdr != 0;
		s.contentGen = e.contentGen;
	}
	s_standHaveGen.store(want, std::memory_order_release);   // published AFTER every slot is uploaded/settled
}

// ID3D11Device's vtable slot 15 (CreatePixelShader: IUnknown 0-2, CreateBuffer 3 ... CreateGeometryShaderWithStreamOutput
// 14). SEH helper without C++ objects: NULL when the object or its vtable is unreadable.
static __declspec(noinline) void* ReadVtableSlot15(const void* obj)
{
	__try
	{
		if (!obj) return NULL;
		void* const* vt = *(void* const* const*)obj;
		const uintptr_t a = (uintptr_t)vt;
		if (a < 0x10000u || a >= 0x00007FFFFFFFFFFFull) return NULL;
		return vt[15];
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		return NULL;
	}
}

// CP4: the SDR gamma hook sits on ONE CreatePixelShader implementation (hook_sdr_gamma.cpp
// ResolveD3D11CreatePixelShader). A device DWM renders with whose slot 15 points elsewhere (a layered / wrapped device)
// creates its shaders past that hook: said once per injection, nothing else changes.
static void NoteCreatePixelShaderSlotOnce(ID3D11Device* dev)
{
	static bool logged = false;
	if (logged || !dev || !GetSdrGammaHookArmed()) return;
	void* const target = (void*)GetCreatePixelShaderTarget();
	if (!target) return;
	void* const slot = ReadVtableSlot15(dev);
	if (slot == target) return;
	logged = true;
	// Clear armed flag so telemetry never claims SDR Gamma 2.2 is armed when DWM's device bypasses it.
	SetSdrGammaHookArmed(false);
	char msg[224];
	snprintf(msg, sizeof(msg),
		"SDR Gamma 2.2: DWM's device %p has CreatePixelShader at %p (vtable slot 15), not the hooked %p - "
		"shaders it creates bypass the SDR gamma hook", (void*)dev, slot, target);
	log_to_file(msg);
}

// Hand the device DWM renders with to the SDR gamma hook (hook_sdr_gamma.cpp; it decides itself whether the switch is
// on). Contained: whatever it does, it never fails this initialisation.
static void SyncSdrGammaForDevice(ID3D11Device* dev)
{
	try
	{
		SyncSdrGammaStateForDevice(dev);
		NoteCreatePixelShaderSlotOnce(dev);
	}
	catch (...)
	{
		LOG_ONLY_ONCE("SDR Gamma 2.2: exception syncing the device state - skipped (the LUT pass is unaffected)")
	}
}

void InitializeStuff(ID3D11Device* inputDevice)
{
	try
	{
		device = inputDevice;
		device->AddRef();
		LOG_ONLY_ONCE("Device successfully gathered")
		LOG_ADDRESS("The device address is: ", device)

		device->GetImmediateContext(&deviceContext);
		LOG_ONLY_ONCE("Got context after device")
		LOG_ADDRESS("The Device context is located at address: ", deviceContext)

		// CP4: once per device DWM renders with, also while the SDR gamma switch is off.
		SyncSdrGammaForDevice(inputDevice);

		{
			// The pass's shaders are created from shipped bytecode (hook_shader_bytecode.h: D3DCompile of hook_shader.h's and
			// peak_detect.h's text, which tests/test_perf.cpp asserts byte for byte): this function runs inside DWM's present, and
			// compiling there froze the desktop for the length of the compile at every injection. No compile-from-source fallback:
			// a device that refuses this bytecode would refuse the same compile's output.
			EXECUTE_WITH_LOG(device->CreateVertexShader(g_hookVsBytecode, sizeof(g_hookVsBytecode), NULL, &vertexShader))
			LOG_ONLY_ONCE("Vertex shader created successfully")
			D3D11_INPUT_ELEMENT_DESC inputElementDesc[] =
			{
				{"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
				{
					"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, D3D11_APPEND_ALIGNED_ELEMENT,
					D3D11_INPUT_PER_VERTEX_DATA, 0
				}
			};
			EXECUTE_WITH_LOG(device->CreateInputLayout(inputElementDesc, ARRAYSIZE(inputElementDesc),
				g_hookVsBytecode, sizeof(g_hookVsBytecode), &inputLayout))
			EXECUTE_WITH_LOG(device->CreatePixelShader(g_hookPsBytecode, sizeof(g_hookPsBytecode), NULL, &pixelShader))
			LOG_ONLY_ONCE("Pixel shader created successfully")
		}
		{
			stride = 4 * sizeof(float);
			numVerts = 4;
			offset = 0;

			D3D11_BUFFER_DESC vertexBufferDesc = {};
			vertexBufferDesc.ByteWidth = stride * (HOOK_MAX_BATCH_RECTS * 6);
			vertexBufferDesc.Usage = D3D11_USAGE_DYNAMIC;
			vertexBufferDesc.BindFlags = D3D11_BIND_VERTEX_BUFFER;
			vertexBufferDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

			EXECUTE_WITH_LOG(device->CreateBuffer(&vertexBufferDesc, NULL, &vertexBuffer))
		}
		{
			D3D11_SAMPLER_DESC samplerDesc = {};
			samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
			samplerDesc.AddressU = samplerDesc.AddressV = samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
			samplerDesc.ComparisonFunc = D3D11_COMPARISON_NEVER;

			EXECUTE_WITH_LOG(device->CreateSamplerState(&samplerDesc, &samplerState))
		}
		UploadInitialLuts(device);
		{
			D3D11_SAMPLER_DESC samplerDesc = {};
			samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
			samplerDesc.AddressU = samplerDesc.AddressV = samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
			samplerDesc.ComparisonFunc = D3D11_COMPARISON_NEVER;

			EXECUTE_WITH_LOG(device->CreateSamplerState(&samplerDesc, &noiseSamplerState))
		}
		{
			D3D11_TEXTURE2D_DESC desc = {};
			desc.Width = NOISE_SIZE;
			desc.Height = NOISE_SIZE;
			desc.MipLevels = 1;
			desc.ArraySize = 1;
			desc.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;   // the tile and its two half-tile shifts in one texel (hook_shader.h)
			desc.SampleDesc.Count = 1;
			desc.SampleDesc.Quality = 0;
			desc.Usage = D3D11_USAGE_IMMUTABLE;
			desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

			static float noise[NOISE_SIZE * NOISE_SIZE * 4];   // 64 KB: not on the present thread's stack
			HookBuildNoiseTexels(noise);

			D3D11_SUBRESOURCE_DATA initData;
			initData.pSysMem = noise;
			initData.SysMemPitch = NOISE_SIZE * 4 * sizeof(float);

			ID3D11Texture2D* tex = NULL;
			EXECUTE_WITH_LOG(device->CreateTexture2D(&desc, &initData, &tex))
			ComReleaseGuard texGuard(tex);
			EXECUTE_WITH_LOG(device->CreateShaderResourceView((ID3D11Resource*)tex, NULL, &noiseTextureView))
		}
		// Explicit default opaque/unscissored/no-depth states so leftover DWM pipeline state never affects our draw.
		{
			D3D11_BLEND_DESC bd = {};
			bd.RenderTarget[0].BlendEnable = FALSE;
			bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
			EXECUTE_WITH_LOG(device->CreateBlendState(&bd, &defaultBlendState))

			D3D11_RASTERIZER_DESC rd = {};
			rd.FillMode = D3D11_FILL_SOLID;
			rd.CullMode = D3D11_CULL_NONE;
			rd.DepthClipEnable = TRUE;
			rd.ScissorEnable = FALSE;
			EXECUTE_WITH_LOG(device->CreateRasterizerState(&rd, &defaultRasterizerState))

			D3D11_DEPTH_STENCIL_DESC dsd = {};
			dsd.DepthEnable = FALSE;
			dsd.StencilEnable = FALSE;
			EXECUTE_WITH_LOG(device->CreateDepthStencilState(&dsd, &defaultDepthStencilState))
		}
		{
			D3D11_BUFFER_DESC constantBufferDesc = {};
			constantBufferDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
			constantBufferDesc.ByteWidth = 48;  // Expanded for tonemap params (3 x float4)
			constantBufferDesc.Usage = D3D11_USAGE_DYNAMIC;
			constantBufferDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

			EXECUTE_WITH_LOG(device->CreateBuffer(&constantBufferDesc, NULL, &constantBuffer))

			D3D11_BUFFER_DESC extraCbDesc = constantBufferDesc;
			extraCbDesc.ByteWidth = 80;   // CP5 ExtraParams b2 (5 x float4)
			EXECUTE_WITH_LOG(device->CreateBuffer(&extraCbDesc, NULL, &extraConstantBuffer))
			LOG_ONLY_ONCE("Constant buffer created (48 bytes)")
		}
		// Create linear sampler for PQ 1D LUT hardware bilinear interpolation
		{
			D3D11_SAMPLER_DESC samplerDesc = {};
			samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
			samplerDesc.AddressU = samplerDesc.AddressV = samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
			samplerDesc.ComparisonFunc = D3D11_COMPARISON_NEVER;
			EXECUTE_WITH_LOG(device->CreateSamplerState(&samplerDesc, &linearSamplerState))
			LOG_ONLY_ONCE("Linear sampler created for PQ LUTs")
		}
		// Generate PQ transfer function LUTs
		{
			const int PQ_LUT_SIZE = 4096;
			const float pq_m1 = 0.1593017578125f;
			const float pq_m2 = 78.84375f;
			const float pq_c1 = 0.8359375f;
			const float pq_c2 = 18.8515625f;
			const float pq_c3 = 18.6875f;

			// PQ OETF: sqrt-domain — entry i = PQ((i/(N-1))^2)
			float oetfData[PQ_LUT_SIZE];
			for (int i = 0; i < PQ_LUT_SIZE; i++) {
				float t = (float)i / (float)(PQ_LUT_SIZE - 1);
				float L = t * t;  // sqrt-domain
				float Y = fmaxf(L, 1e-12f);
				float Ym = powf(Y, pq_m1);
				oetfData[i] = powf((pq_c1 + pq_c2 * Ym) / (1.0f + pq_c3 * Ym), pq_m2);
			}

			// PQ EOTF: uniform — entry i = EOTF(i/(N-1))
			float eotfData[PQ_LUT_SIZE];
			for (int i = 0; i < PQ_LUT_SIZE; i++) {
				float pq = (float)i / (float)(PQ_LUT_SIZE - 1);
				float Vm = powf(fmaxf(pq, 1e-12f), 1.0f / pq_m2);
				float t = fmaxf(Vm - pq_c1, 0.0f) / fmaxf(pq_c2 - pq_c3 * Vm, 1e-12f);
				eotfData[i] = powf(t, 1.0f / pq_m1);
			}

			D3D11_TEXTURE2D_DESC pqDesc = {};
			pqDesc.Width = PQ_LUT_SIZE;
			pqDesc.Height = 1;
			pqDesc.MipLevels = 1;
			pqDesc.ArraySize = 1;
			pqDesc.Format = DXGI_FORMAT_R32_FLOAT;
			pqDesc.SampleDesc.Count = 1;
			pqDesc.Usage = D3D11_USAGE_IMMUTABLE;
			pqDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;

			D3D11_SUBRESOURCE_DATA oetfInit = {};
			oetfInit.pSysMem = oetfData;
			oetfInit.SysMemPitch = PQ_LUT_SIZE * sizeof(float);
			EXECUTE_WITH_LOG(device->CreateTexture2D(&pqDesc, &oetfInit, &pqOetfTexture))
			EXECUTE_WITH_LOG(device->CreateShaderResourceView((ID3D11Resource*)pqOetfTexture, NULL, &pqOetfSRV))

			D3D11_SUBRESOURCE_DATA eotfInit = {};
			eotfInit.pSysMem = eotfData;
			eotfInit.SysMemPitch = PQ_LUT_SIZE * sizeof(float);
			EXECUTE_WITH_LOG(device->CreateTexture2D(&pqDesc, &eotfInit, &pqEotfTexture))
			EXECUTE_WITH_LOG(device->CreateShaderResourceView((ID3D11Resource*)pqEotfTexture, NULL, &pqEotfSRV))

			LOG_ONLY_ONCE("PQ transfer LUTs created (4096-entry OETF sqrt-domain + EOTF uniform)")
		}
		// Peak detection constant buffer (shared; the per-monitor peak state is created lazily
		// in RenderLUT — GetPeakSlot)
		{
			D3D11_BUFFER_DESC peakCbDesc = {};
			peakCbDesc.ByteWidth = 32;  // 8 floats
			peakCbDesc.Usage = D3D11_USAGE_DYNAMIC;
			peakCbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
			peakCbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
			EXECUTE_WITH_LOG(device->CreateBuffer(&peakCbDesc, NULL, &peakCB))
			// the smoothing pass's draw arguments (non-fatal: without them a dynamic-peak present takes the FALD
			// layer's full path, as before 2026-10-22)
			if (FAILED(CreatePeakArgsBuffer(device, &peakArgsBuf, &peakArgsUAV)))
				log_to_file("WARNING: peak draw-argument buffer failed - the FALD layer's change-driven path is off with a dynamic peak");

			LOG_ONLY_ONCE("Peak detection resources created")
		}
		// Peak detection compute shaders (shipped bytecode, as above) - both or neither: the pixel shader's dynamic-peak
		// input is only valid when the smoothing pass runs after the reduction.
		{
			HRESULT hr = device->CreateComputeShader(g_hookPeakReduceCsBytecode, sizeof(g_hookPeakReduceCsBytecode), NULL, &peakDetectCS);
			if (SUCCEEDED(hr))
				hr = device->CreateComputeShader(g_hookPeakSmoothCsBytecode, sizeof(g_hookPeakSmoothCsBytecode), NULL, &peakSmoothCS);
			if (SUCCEEDED(hr) && peakDetectCS && peakSmoothCS) {
				LOG_ONLY_ONCE("Peak detection compute shaders created OK")
			} else {
				RELEASE_IF_NOT_NULL(peakDetectCS)
				RELEASE_IF_NOT_NULL(peakSmoothCS)
				log_to_file("WARNING: Peak detection compute shaders could not be created - dynamic tonemapping disabled");
			}
		}

		// (The FALD layer's shaders are not compiled here: RenderLUT asks for them when a monitor needs the layer.)
	}
	catch (std::exception& ex)
	{
		std::stringstream ex_message;
		ex_message << "Exception caught at line " << __LINE__ << ": " << ex.what() << std::endl;
		log_to_file(ex_message.str().c_str());
		UninitializeStuff();
		return;
	}
	catch (...)
	{
		std::stringstream ex_message;
		ex_message << "Exception caught at line " << __LINE__ << ": (unknown)" << std::endl;
		log_to_file(ex_message.str().c_str());
		UninitializeStuff();
		return;
	}
}

void UninitializeStuff()
{
	RELEASE_IF_NOT_NULL(device)
	RELEASE_IF_NOT_NULL(deviceContext)
	RELEASE_IF_NOT_NULL(vertexShader)
	RELEASE_IF_NOT_NULL(pixelShader)
	RELEASE_IF_NOT_NULL(inputLayout)
	RELEASE_IF_NOT_NULL(vertexBuffer)
	RELEASE_IF_NOT_NULL(samplerState)
	for (int i = 0; i < HOOK_STAGING_SLOTS; i++)
	{
		RELEASE_IF_NOT_NULL(texture[i])
		RELEASE_IF_NOT_NULL(textureView[i])
		textureDesc[i] = {};
	}
	RELEASE_IF_NOT_NULL(defaultBlendState)
	RELEASE_IF_NOT_NULL(defaultRasterizerState)
	RELEASE_IF_NOT_NULL(defaultDepthStencilState)
	RELEASE_IF_NOT_NULL(noiseSamplerState)
	RELEASE_IF_NOT_NULL(noiseTextureView)
	RELEASE_IF_NOT_NULL(constantBuffer)
	RELEASE_IF_NOT_NULL(extraConstantBuffer)
	RELEASE_IF_NOT_NULL(linearSamplerState)
	RELEASE_IF_NOT_NULL(pqOetfTexture)
	RELEASE_IF_NOT_NULL(pqOetfSRV)
	RELEASE_IF_NOT_NULL(pqEotfTexture)
	RELEASE_IF_NOT_NULL(pqEotfSRV)
	RELEASE_IF_NOT_NULL(peakDetectCS)
	RELEASE_IF_NOT_NULL(peakSmoothCS)
	ReleasePeakSlots();
	RELEASE_IF_NOT_NULL(peakCB)
	RELEASE_IF_NOT_NULL(peakArgsUAV)
	RELEASE_IF_NOT_NULL(peakArgsBuf)
	ReleaseMhcPreview();
	// FALD: the per-monitor resources first (they hold views onto DWM's device), then the shaders.
	FaldReleaseAll();
	FaldReleaseShaders();
	s_faldInitTried = false;
	ReleaseBeaconProbes();
	ReleaseTelemetryMapping();
	s_numCachedContexts = 0;
	ReleaseAllLuts();
}


bool RenderLUT(void* cOverlayContext, ID3D11Texture2D* backBuffer, struct tagRECT* rects, int numRects)
{
	if (!device || !deviceContext) return false;   // no resources (a failed init): nothing is applied, nothing is dereferenced

	// Multi-GPU safety + TDR recovery: DWM on hybrid iGPU+dGPU laptops can present swap chains from a
	// second adapter, OR DWM can recreate its primary device after a TDR (Win+Ctrl+Shift+B).
	// Never feed a foreign-device texture into our deviceContext; if OUR device was removed, mark
	// s_initFailed so NoteRenderInitFailed() triggers clean host watchdog re-injection.
	{
		ID3D11Device* bbDev = NULL;
		backBuffer->GetDevice(&bbDev);
		const bool foreignDev = (bbDev != device);
		if (bbDev) bbDev->Release();
		if (foreignDev) {
			const HRESULT removedHr = device->GetDeviceRemovedReason();
			if (removedHr != S_OK) {
				char msg[160];
				snprintf(msg, sizeof(msg), "D3D11 device removed/reset (TDR, hr=0x%08X) in RenderLUT — requesting watchdog re-injection",
					(unsigned)removedHr);
				log_to_file(msg);
				s_initFailed = true;
			} else {
				LOG_ONLY_ONCE("WARNING: foreign D3D11 device backBuffer skipped (multi-GPU)")
			}
			MarkContextCopiesStale(cOverlayContext);
			RecordContextBypassTelemetry(cOverlayContext, 0u, DWM_HOOK_BYPASS_FOREIGN_DEV);
			return false;
		}
	}

	ID3D11RenderTargetView* renderTargetView;

	D3D11_TEXTURE2D_DESC newBackBufferDesc;
	backBuffer->GetDesc(&newBackBufferDesc);

	// Universal, offset-free hardware-protected DRM guard across all Windows builds.
	if (newBackBufferDesc.MiscFlags & (D3D11_RESOURCE_MISC_HW_PROTECTED | D3D11_RESOURCE_MISC_RESTRICTED_CONTENT))
	{
		static bool s_loggedProt = false;
		if (!s_loggedProt) {
			s_loggedProt = true;
			char msg[128];
			snprintf(msg, sizeof(msg), "Skipping hardware-protected / restricted backBuffer (MiscFlags=0x%X)",
				(unsigned)newBackBufferDesc.MiscFlags);
			log_to_file(msg);
		}
		MarkContextCopiesStale(cOverlayContext);
		RecordContextBypassTelemetry(cOverlayContext, (uint32_t)newBackBufferDesc.Format, DWM_HOOK_BYPASS_PROTECTED);
		return false;
	}

	// Flip-model swap chains cannot be typed _SRGB (DXGI spec); omitting _UNORM_SRGB avoids double-gamma on an _SRGB RTV.
	int index = -1;
	int colorMode = 0;  // 0=SDR 8/10-bit, 1=HDR, 2=ACM SDR
	DXGI_FORMAT stagingTexFmt = newBackBufferDesc.Format;
	DXGI_FORMAT stagingSrvFmt = newBackBufferDesc.Format;
	if (newBackBufferDesc.Format == DXGI_FORMAT_B8G8R8A8_UNORM)
	{
		index = 0;
		colorMode = 0;  // Legacy SDR (BGRA8)
		stagingTexFmt = DXGI_FORMAT_B8G8R8A8_UNORM;
		stagingSrvFmt = DXGI_FORMAT_B8G8R8A8_UNORM;
	}
	else if (newBackBufferDesc.Format == DXGI_FORMAT_R8G8B8A8_UNORM)
	{
		index = 2;
		colorMode = 0;  // Legacy SDR (RGBA8)
		stagingTexFmt = DXGI_FORMAT_R8G8B8A8_UNORM;
		stagingSrvFmt = DXGI_FORMAT_R8G8B8A8_UNORM;
	}
	else if (newBackBufferDesc.Format == DXGI_FORMAT_R10G10B10A2_UNORM)
	{
		index = 3;
		colorMode = 0;  // Legacy SDR (10-bit)
		stagingTexFmt = DXGI_FORMAT_R10G10B10A2_UNORM;
		stagingSrvFmt = DXGI_FORMAT_R10G10B10A2_UNORM;
	}
	else if (newBackBufferDesc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT)
	{
		// FP16 backbuffer is either HDR (scRGB, PQ pipeline) or ACM SDR (scRGB, sRGB
		// pipeline). The monitor's *current* mode is the only correct discriminator:
		// a configured HDR LUT does NOT mean the monitor is in HDR right now — users
		// keep an HDR LUT loaded across HDR/SDR mode switches — so LUT presence must
		// not force the pipeline. The previous "prefer HDR LUT presence" heuristic
		// pinned every ACM-SDR monitor to the HDR pipeline whenever an HDR LUT was
		// configured: it ran PQ math on SDR content and silently ignored the SDR LUT.
		// g_monitorHdrStates is fed by the debounced shared-memory monitor updates, so
		// it is already safe against transient re-brokering / fullscreen-video HDR
		// flips, and IsMonitorHdr defaults to SDR (the safe pipeline) when unknown.
		int monLeft = 0, monTop = 0;
		GetMonitorPositionFromContext(cOverlayContext, monLeft, monTop);

		index = 1;  // FP16 staging texture either way

		// Use the known monitor mode when this position is in the detected state list.
		// Only fall back to LUT-presence evidence when the position is absent (e.g. a
		// bogus/uncached context position) — there monitor state is genuinely unknown.
		bool monKnown = false, monIsHdr = false;
		AcquireSRWLockShared(&g_hookStateLock);
		for (int m = 0; m < g_numMonitorHdrStates; m++) {
			if (g_monitorHdrStates[m].left == monLeft && g_monitorHdrStates[m].top == monTop) {
				monKnown = true;
				monIsHdr = g_monitorHdrStates[m].isHdr;
				break;
			}
		}
		ReleaseSRWLockShared(&g_hookStateLock);
		if (monKnown) {
			colorMode = monIsHdr ? 1 : 2;  // 1=HDR, 2=ACM SDR
		} else {
			bool hdrLutAtPos = false, sdrLutAtPos = false;
			HasMonitorLutForModes(monLeft, monTop, sdrLutAtPos, hdrLutAtPos);
			// Only an HDR-only hint routes to HDR; both-or-neither defaults to ACM SDR.
			colorMode = (hdrLutAtPos && !sdrLutAtPos) ? 1 : 2;
		}
	}

	// Log per-context info for diagnostics, once per context. A ring of the most recent contexts: the old
	// fixed 8-entry table never recorded a 9th, so from then on every new context logged on EVERY present
	// (synchronous file I/O in dwm.exe's present path — DWM makes a new context on each modeset).
	{
		static void* loggedContexts[32] = {};
		static int numLoggedContexts = 0;
		static int nextLoggedSlot = 0;
		bool alreadyLogged = false;
		for (int lc = 0; lc < numLoggedContexts; lc++) {
			if (loggedContexts[lc] == cOverlayContext) { alreadyLogged = true; break; }
		}
		if (!alreadyLogged) {
			int dbgLeft = 0, dbgTop = 0;
			GetMonitorPositionFromContext(cOverlayContext, dbgLeft, dbgTop);
			char msg[256];
			snprintf(msg, sizeof(msg), "RenderLUT: ctx=%p pos=(%d,%d) fmt=%d size=%ux%u colorMode=%d",
				cOverlayContext, dbgLeft, dbgTop, (int)newBackBufferDesc.Format,
				newBackBufferDesc.Width, newBackBufferDesc.Height, colorMode);
			log_to_file(msg);
			loggedContexts[nextLoggedSlot] = cOverlayContext;
			nextLoggedSlot = (nextLoggedSlot + 1) % 32;
			if (numLoggedContexts < 32) numLoggedContexts++;
		}
	}

	// For ACM SDR, look for SDR LUT (isHdr=false); for HDR, look for HDR LUT
	bool lookForHdrLut = (colorMode == 1);
	int monLeft = 0, monTop = 0;
	int routingMethod = CTXPOS_UNKNOWN;
	if (index != -1) {
		GetMonitorPositionFromContext(cOverlayContext, monLeft, monTop);
		int ci = FindCacheIndex(cOverlayContext);
		if (ci >= 0) routingMethod = g_contextPosCache[ci].method;
	}
	// Snapshot tonemap, FALD, and V2 monitor state under g_hookStateLock (shared) so a concurrent
	// UpdateLocalTonemapFromShared() cannot mutate or shrink the tables mid-present.
	LocalTonemapParams tpCopy = {};
	bool hasTp = false;
	LocalFaldParams fpCopy = {};
	bool hasFp = false;
	MonitorHdrState monStateCopy = {};
	bool hasMonState = false;
	unsigned int monW = 0, monH = 0;
	{
		AcquireSRWLockShared(&g_hookStateLock);
		if (const LocalTonemapParams* p = FindTonemapForMonitor(monLeft, monTop)) { tpCopy = *p; hasTp = true; }
		if (const LocalFaldParams* p = FindFaldForMonitor(monLeft, monTop)) { fpCopy = *p; hasFp = true; }
		for (int s = 0; s < g_numMonitorHdrStates; s++) {
			if (g_monitorHdrStates[s].left == monLeft && g_monitorHdrStates[s].top == monTop) {
				monStateCopy = g_monitorHdrStates[s];
				hasMonState = true;
				monW = monStateCopy.width;
				monH = monStateCopy.height;
				break;
			}
		}
		ReleaseSRWLockShared(&g_hookStateLock);
	}
	const LocalTonemapParams* tp = hasTp ? &tpCopy : NULL;
	const LocalFaldParams* fpSnap = hasFp ? &fpCopy : NULL;

	// Hot 3D LUT delivery: sync any newly published LUT blob BEFORE VRR passthrough bypass or SRV
	// acquisition, so live LUT swaps still ack cleanly even while a display is temporarily in VRR passthrough.
	if (index != -1 && hasMonState && (monStateCopy.lutGen[0] != 0 || monStateCopy.lutGen[1] != 0)) {
		uint32_t lutHostPid = monStateCopy.hostPid ? monStateCopy.hostPid : (fpSnap ? fpSnap->hostPid : 0u);
		if (lutHostPid != 0)
			SyncHotLutDelivery(device, monLeft, monTop, lutHostPid, monStateCopy.lutGen);
	}

	// CP3: Per-window VRR passthrough fast-suspend — active ONLY when Selective iFlip is actually installed
	// (so default-config hook mode preserves legacy behavior and never strips calibration while still composed).
	if (index != -1 && hasMonState && HookSelectiveIFlipActive() &&
	    (monStateCopy.policyFlags & DWM_HOOK_POLICY_VRR_PASSTHROUGH) != 0) {
		FaldMarkStale(monLeft, monTop);
		PeakSourceMarkStale(monLeft, monTop);
		RecordMonitorTelemetry(monLeft, monTop, &monStateCopy,
			(uint32_t)newBackBufferDesc.Format, (uint32_t)colorMode, (uint32_t)routingMethod,
			DWM_HOOK_BYPASS_VRR_SUSPEND, false, false);
		return false;
	}

	// Acquire a refcounted SRV snapshot of this monitor's 3D LUT (safe across concurrent hot LUT swaps).
	BoundLut boundLut = { NULL, 0, 0 };
	ComReleaseGuard lutSrvGuard;
	if (index != -1) {
		boundLut = AcquireMonitorLutSRV(device, monLeft, monTop, lookForHdrLut);
		lutSrvGuard.p = boundLut.srv;
	}
	bool hasLut = (boundLut.srv != NULL && boundLut.size > 0);
	bool tmEnabled = (colorMode == 1 && tp && tp->enabled);
	// Live edit preview & standing MHC stage: sync outside the lock (one atomic load when unchanged), then snapshot
	// the matched COM views and generation under s_mhcStageLock (shared) so a concurrent sync/release cannot UAF or
	// zero contentGen before ackGen is written. Standing stages require trusted routing (never a twin coin toss).
	bool mhcPreviewOn = false;
	unsigned int mhcPreviewAckGen = 0;
	int mhcStandSlot = -1;
	unsigned int mhcStandContentGen = 0;
	ID3D11Buffer* mhcBoundCB = NULL;
	ID3D11ShaderResourceView* mhcBoundSRV = NULL;
	ComReleaseGuard mhcBoundCBGuard;
	ComReleaseGuard mhcBoundSRVGuard;
	if (index != -1) {
		MhcPreviewSync();
		MhcStandingSync();
		AcquireSRWLockShared(&s_mhcStageLock);
		if (s_mhc.on && monLeft == s_mhc.left && monTop == s_mhc.top &&
		    (colorMode == 1) == s_mhc.hdr && s_mhcSRV && s_mhcCB) {
			mhcPreviewOn = true;
			mhcPreviewAckGen = s_mhcHaveGen.load(std::memory_order_relaxed);
			mhcBoundCB = s_mhcCB;
			mhcBoundSRV = s_mhcSRV;
			mhcBoundCB->AddRef();
			mhcBoundSRV->AddRef();
			mhcBoundCBGuard.p = mhcBoundCB;
			mhcBoundSRVGuard.p = mhcBoundSRV;
		} else if (FaldRoutingTrusted(cOverlayContext)) {
			for (int i = 0; i < MAX_DWM_HOOK_MONITORS; i++) {
				const MhcStandSlot& s = s_stand[i];
				if (s.on && monLeft == s.left && monTop == s.top && (colorMode == 1) == s.hdr && s.srv && s.cb) {
					mhcStandSlot = i;
					mhcStandContentGen = s.contentGen;
					mhcBoundCB = s.cb;
					mhcBoundSRV = s.srv;
					mhcBoundCB->AddRef();
					mhcBoundSRV->AddRef();
					mhcBoundCBGuard.p = mhcBoundCB;
					mhcBoundSRVGuard.p = mhcBoundSRV;
					break;
				}
			}
		}
		ReleaseSRWLockShared(&s_mhcStageLock);
	}
	bool mhcOn = mhcPreviewOn || mhcStandSlot >= 0;
	// The 3D LUT stage is bypassed for this monitor: present as a monitor without a cube (tonemap and FALD
	// still run). The host requests a full recompose with the change, so no corrected pixels linger.
	if (hasLut && tp && tp->lutOff) hasLut = false;

	// FALD correction (hook_fald.h). FP16 back buffers only: index 1 is colorMode 1 (HDR) and 2 (ACM
	// SDR), the two modes that carry the scRGB domain the layer is defined in; colorMode 0 never
	// does. The layer needs the whole frame, so switching it on also switches this context off
	// dirty-rect rendering for as long as it is on — see the draw block below.
	FaldMonitor* faldMon = NULL;
	// The entry FaldAcquire lends this present is returned when RenderLUT leaves, on every path (an exception included):
	// until then no swap, build, stale mark or release of another present thread touches it (hook_fald.h FaldReturn).
	struct FaldBorrowScope {
		FaldMonitor* m = NULL;
		~FaldBorrowScope() { if (m) FaldReturn(m); }
	} faldBorrow;
	// The layer's shaders, when this monitor needs the layer: its switch is on, or the host announced a live panel file for
	// it (the delivery below is only taken with the shaders ready). They are created from shipped bytecode, a bounded slice
	// of work per present of such a monitor (hook_fald.h FaldInitShadersStep: nothing is compiled, no present waits for the
	// whole set); until the last slice FaldShadersReady() is false and this present takes the path without the layer, as
	// every FALD call site below already does. A creation the layer cannot run without failing is final for the attach
	// (FaldShadersFailed, logged by the layer; s_faldInitTried then only keeps the warning to one line).
	if (index != -1 && !FaldShadersReady() && !FaldShadersFailed())
	{
		if (fpSnap && (DwmHookFaldEnabled(fpSnap->flags) || (fpSnap->hasTuning && (fpSnap->tuning.panelGen[0] || fpSnap->tuning.panelGen[1]))))
		{
			if (!FaldInitShadersStep(device, deviceContext))
			{
				if (FaldShadersFailed() && !s_faldInitTried) {
					s_faldInitTried = true;
					log_to_file("WARNING: FALD shader init failed - the correction layer stays off");
				} else if (!FaldShadersFailed()) {
					// Still stepping through shader objects: wake this monitor so a static desktop completes init quickly.
					FaldRequestInitStepWake(monLeft, monTop);
				}
			}
		}
	}
	// A panel file the host delivered live for this monitor (either mode) since the last present: taken into the
	// panel table now, so FaldAcquire below swaps it in before any pass of this present (hook_fald.h).
	if (index != -1 && FaldShadersReady())
	{
		if (fpSnap && fpSnap->hasTuning) FaldSyncPanelDeliveries(monLeft, monTop, fpSnap->hostPid, fpSnap->tuning.panelGen);
	}
	// CP5 optional in-DWM display modules (deband, CAT16 circadian warmth, real-time analysis).
	// Evaluated BEFORE FALD acquisition so false-color analysis overlays suppress FALD zone simulation.
	uint32_t extraFlags = 0u;
	float extraDebandStrength = 0.0f;
	uint32_t extraAnalysisMode = 0u;
	if (hasMonState) {
		if ((monStateCopy.policyFlags & DWM_HOOK_POLICY_DEBAND) != 0u && colorMode != 0 &&
		    std::isfinite(monStateCopy.debandStrength) && monStateCopy.debandStrength > 0.0f) {
			extraDebandStrength = monStateCopy.debandStrength > 1.0f ? 1.0f : monStateCopy.debandStrength;
			extraFlags |= 1u;
		}
		if ((monStateCopy.policyFlags & DWM_HOOK_POLICY_WARMTH) != 0u) {
			extraFlags |= 2u;
		}
		const uint32_t aMode = (monStateCopy.policyFlags & DWM_HOOK_POLICY_ANALYSIS_MASK) >> DWM_HOOK_POLICY_ANALYSIS_SHIFT;
		if (aMode >= 1u && aMode <= 3u) {
			extraAnalysisMode = aMode;
			extraFlags |= (aMode << 8u);
		}
	}
	bool hasExtraModule = (extraFlags != 0u);
	bool debandOn = ((extraFlags & 1u) != 0u);

	if (index == 1 && FaldShadersReady() && extraAnalysisMode == 0u)
	{
		if (fpSnap && DwmHookFaldEnabled(fpSnap->flags) && FaldRoutingTrusted(cOverlayContext))
		{
			bool faldBuildInProgress = false;
			faldMon = FaldAcquireStepped(monLeft, monTop, colorMode == 1,
				newBackBufferDesc.Width, newBackBufferDesc.Height, newBackBufferDesc.Format,
				FALD_BUILD_STEP_BUDGET_US, &faldBuildInProgress);
			faldBorrow.m = faldMon;   // kept even if faldMon is cleared below (the entry was used: FaldUpdateClean)
			if (faldMon) {
				FaldSetLiveSettings(faldMon, DwmHookFaldDebugMode(fpSnap->flags), DwmHookFaldPedMode(fpSnap->flags),
					DwmHookFaldStar(fpSnap->flags) != 0,
					fpSnap->hasTuning ? &fpSnap->tuning : NULL, monW, monH,
					DwmHookFaldCoreForce(fpSnap->flags) != 0, DwmHookFaldCoreMode(fpSnap->flags),
					DwmHookFaldConvHint(fpSnap->flags));
			}
			// Feed this present's dirty rects into the layer's clean source. Until a full-frame
			// composition has primed it, the layer stays off and this present takes the ordinary
			// dirty-rect path below (the host forces a full recompose when the layer is switched on).
			// With the deband on, the LUT pass also redraws the ring its taps reach around each rect (expandedRects
			// below, the same 4 px): the layer's change-driven path has to cover it.
			const int debandMargin = debandOn ? HOOK_DEBAND_MARGIN_PX : 0;
			if (faldMon && !FaldUpdateClean(faldMon, backBuffer, rects, numRects, debandMargin))
				faldMon = NULL;
			else if (!faldMon && !faldBuildInProgress)
				FaldMarkStale(monLeft, monTop);
		}
		else
		{
			// The layer is on for this display but its routing is a twin guess: refused, and said so to the host
			// (hook_fald.h FaldReportRefusal: change-gated, never waits, no I/O). When switched off, clear any
			// stale refusal published earlier so re-enabling does not flash an outdated fault.
			if (fpSnap && DwmHookFaldEnabled(fpSnap->flags))
				FaldReportRefusal(monLeft, monTop, colorMode == 1, DWM_HOOK_FALD_REFUSAL_TWIN_ROUTING);
			else if (fpSnap && !DwmHookFaldEnabled(fpSnap->flags))
				FaldReportRefusal(monLeft, monTop, colorMode == 1, DWM_HOOK_FALD_REFUSAL_NONE);
			FaldMarkStale(monLeft, monTop);
		}
		FaldPollDumpRequest();   // heavily throttled inside; arms a one-shot field dump
	}
	else if (index != -1 && FaldShadersReady())
	{
		// A non-FP16 present of this position (legacy SDR after an ACM/HDR switch), or analysis overlay active:
		// the layer never runs on it, and the FALD entries' copies / LED-lag state are void from here on.
		if (colorMode == 0 && extraAnalysisMode == 0u && fpSnap && DwmHookFaldEnabled(fpSnap->flags))
			FaldReportRefusal(monLeft, monTop, false, DWM_HOOK_FALD_REFUSAL_LEGACY_SDR);
		FaldMarkStale(monLeft, monTop);
	}

	// The layer's intermediate is made on demand (hook_fald.h FaldIntermediateRTV): only a present with a pass before the
	// layer needs it — a LUT, the tone map, the live edit preview, or an active CP5 display module (a standing MHC stage
	// never meets the layer: it is suppressed below while FALD is on). Without one the layer reads its clean copy directly.
	if (faldMon && (hasLut || tmEnabled || mhcPreviewOn || hasExtraModule) && !FaldIntermediateRTV(faldMon))
	{
		FaldReportRefusal(monLeft, monTop, colorMode == 1, DWM_HOOK_FALD_REFUSAL_BUILD_FAILED);
		FaldMarkStale(monLeft, monTop);
		faldMon = NULL;
	}
	const bool faldOn = (faldMon != NULL);

	// Dynamic peak detection and FP16 deband both want this monitor's clean uncorrected frame copy.
	// With FALD on that is the layer's clean copy; otherwise the slot's own source copy (PeakSourceUpdate below).
	// Every present of this monitor that does not feed the latter leaves it stale.
	// Gate dynamic peak on tonemapTargetNits > 203.0f (matches hook_shader.h:187 so no wasted CS dispatches when bypassed).
	const bool wantPeak = tmEnabled && tp->dynamicPeak && tp->targetPeakNits > 203.0f && peakDetectCS && peakSmoothCS && peakCB;
	if (index != -1) {
		if ((!wantPeak && !debandOn) || faldOn)
			PeakSourceMarkStale(monLeft, monTop);
		else if (!wantPeak)
			ResetPeakDispatchQpc(monLeft, monTop);
	}

	// Skip if unsupported format OR no LUT AND no tonemap AND no FALD AND no live edit preview AND no CP5 module
	if (index == -1)
	{
		MarkContextCopiesStale(cOverlayContext);
		RecordContextBypassTelemetry(cOverlayContext, (uint32_t)newBackBufferDesc.Format, DWM_HOOK_BYPASS_UNSUP_FMT);
		return false;
	}
	if (!hasLut && !tmEnabled && !faldOn && !mhcOn && !hasExtraModule)
	{
		RecordMonitorTelemetry(monLeft, monTop, hasMonState ? &monStateCopy : NULL,
			(uint32_t)newBackBufferDesc.Format, (uint32_t)colorMode, (uint32_t)routingMethod,
			DWM_HOOK_BYPASS_NO_WORK, false, false);
		return false;
	}

	D3D11_TEXTURE2D_DESC oldTextureDesc = textureDesc[index];
	if (!texture[index] || !textureView[index] ||
	    oldTextureDesc.Format != stagingTexFmt ||
	    newBackBufferDesc.Width > oldTextureDesc.Width || newBackBufferDesc.Height > oldTextureDesc.Height)
	{
		// Release old and null the slots before recreating, so a throw from
		// CreateTexture2D/CreateShaderResourceView leaves slots cleanly empty
		// rather than dangling (next RenderLUT would Release() a freed pointer).
		if (texture[index] != NULL)
		{
			texture[index]->Release();
			texture[index] = NULL;
		}
		if (textureView[index] != NULL)
		{
			textureView[index]->Release();
			textureView[index] = NULL;
		}
		textureDesc[index] = {};

		UINT newWidth = (oldTextureDesc.Format == stagingTexFmt)
			? max(newBackBufferDesc.Width, oldTextureDesc.Width) : newBackBufferDesc.Width;
		UINT newHeight = (oldTextureDesc.Format == stagingTexFmt)
			? max(newBackBufferDesc.Height, oldTextureDesc.Height) : newBackBufferDesc.Height;

		D3D11_TEXTURE2D_DESC newTextureDesc = newBackBufferDesc;
		newTextureDesc.Format = stagingTexFmt;
		newTextureDesc.Width = newWidth;
		newTextureDesc.Height = newHeight;
		newTextureDesc.Usage = D3D11_USAGE_DEFAULT;
		newTextureDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
		newTextureDesc.CPUAccessFlags = 0;
		newTextureDesc.MiscFlags = 0;

		D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
		srvDesc.Format = stagingSrvFmt;
		srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
		srvDesc.Texture2D.MipLevels = 1;

		ID3D11Texture2D* newTex = NULL;
		ID3D11ShaderResourceView* newView = NULL;
		EXECUTE_WITH_LOG(device->CreateTexture2D(&newTextureDesc, NULL, &newTex))
		ComReleaseGuard newTexGuard(newTex);
		EXECUTE_WITH_LOG(device->CreateShaderResourceView((ID3D11Resource*)newTex, &srvDesc, &newView))
		texture[index] = newTex;
		newTexGuard.p = NULL;
		textureView[index] = newView;
		textureDesc[index] = newTextureDesc;
	}

	const float bbW = (float)newBackBufferDesc.Width;
	const float bbH = (float)newBackBufferDesc.Height;

	// The pass runs for a LUT, tonemap, the live edit preview or a standing MHC stage; FALD (which follows the pass)
	// never meets either: the host holds FALD (and tone mapping) off on the previewed display (src/mhc_preview.h
	// MhcPreviewHolds) and publishes no standing stage for a display whose FALD layer is on (src/mhc_fallback.h).
	// Defense in depth: if a 1-frame race turns FALD on before WM_MHC_FALLBACK withdraws the stage, suppress it here.
	if (faldOn && mhcStandSlot >= 0) {
		mhcStandSlot = -1;
		mhcStandContentGen = 0;
		mhcOn = mhcPreviewOn;
		if (!mhcPreviewOn) { mhcBoundCB = NULL; mhcBoundSRV = NULL; }
	}
	bool hasLutOrTonemap = (hasLut || tmEnabled || mhcOn || hasExtraModule);

	if (hasLutOrTonemap || faldOn) {
	  renderTargetView = NULL;
	  // (no pass before the layer: no intermediate — the LUT pass draws nothing and the layer reads its clean copy)
	  ID3D11RenderTargetView* faldRTV = (faldOn && hasLutOrTonemap) ? FaldIntermediateRTV(faldMon) : NULL;

	  // RAII guard: saves DWM's Blend/RS/DS/GS/HS/DS states, binds our explicit opaque/unscissored/no-depth defaults,
	  // and unconditionally restores DWM's states and clears every binding we touched on both normal return and unwind.
	  struct RenderStateGuard {
		ID3D11DeviceContext* ctx;
		ID3D11RenderTargetView*& rtv;
		bool faldUsed;
		bool faldAlreadyUnbound = false;
		ID3D11BlendState* prevBlend = NULL;
		FLOAT prevBlendFactor[4] = {};
		UINT prevSampleMask = 0xFFFFFFFFu;
		ID3D11RasterizerState* prevRS = NULL;
		ID3D11DepthStencilState* prevDS = NULL;
		UINT prevStencilRef = 0;
		ID3D11GeometryShader* prevGS = NULL;
		ID3D11HullShader* prevHS = NULL;
		ID3D11DomainShader* prevDomainS = NULL;
		UINT prevNumViewports = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
		D3D11_VIEWPORT prevViewports[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
		UINT prevNumScissors = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
		D3D11_RECT prevScissors[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {};
		D3D11_PRIMITIVE_TOPOLOGY prevTopology = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
		RenderStateGuard(ID3D11DeviceContext* c, ID3D11RenderTargetView*& r, bool fald)
			: ctx(c), rtv(r), faldUsed(fald) {
			ctx->OMGetBlendState(&prevBlend, prevBlendFactor, &prevSampleMask);
			ctx->RSGetState(&prevRS);
			ctx->OMGetDepthStencilState(&prevDS, &prevStencilRef);
			ctx->GSGetShader(&prevGS, NULL, NULL);
			ctx->HSGetShader(&prevHS, NULL, NULL);
			ctx->DSGetShader(&prevDomainS, NULL, NULL);
			if (prevGS) ctx->GSSetShader(NULL, NULL, 0);
			if (prevHS) ctx->HSSetShader(NULL, NULL, 0);
			if (prevDomainS) ctx->DSSetShader(NULL, NULL, 0);
			ctx->RSGetViewports(&prevNumViewports, prevViewports);
			ctx->RSGetScissorRects(&prevNumScissors, prevScissors);
			ctx->IAGetPrimitiveTopology(&prevTopology);
			const FLOAT zeroBlend[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
			if (defaultBlendState) ctx->OMSetBlendState(defaultBlendState, zeroBlend, 0xFFFFFFFFu);
			if (defaultRasterizerState) ctx->RSSetState(defaultRasterizerState);
			if (defaultDepthStencilState) ctx->OMSetDepthStencilState(defaultDepthStencilState, 0);
		}
		~RenderStateGuard() {
			if (faldUsed && !faldAlreadyUnbound) {
				ID3D11ShaderResourceView* nullSRVs[HOOK_FALD_SRV_SLOTS] = {};
				ctx->PSSetShaderResources(0, HOOK_FALD_SRV_SLOTS, nullSRVs);
				ctx->PSSetShaderResources(40, 13, nullSRVs);
				ctx->CSSetShaderResources(0, HOOK_FALD_SRV_SLOTS, nullSRVs);
				ctx->CSSetShaderResources(40, 13, nullSRVs);
				ID3D11UnorderedAccessView* nullUAVs[HOOK_FALD_UAV_SLOTS] = {};
				ctx->CSSetUnorderedAccessViews(0, HOOK_FALD_UAV_SLOTS, nullUAVs, NULL);
				ID3D11SamplerState* nullSamplers[3] = {};
				ctx->PSSetSamplers(0, 3, nullSamplers);
				ctx->CSSetSamplers(0, 1, nullSamplers);
				ID3D11Buffer* nullCBs[4] = {};
				ctx->PSSetConstantBuffers(0, 4, nullCBs);
				ctx->CSSetConstantBuffers(0, 4, nullCBs);
				ctx->CSSetShader(NULL, NULL, 0);
			} else if (!faldUsed) {
				// Plain LUT / tonemap pass binds PS t0..t6, PS s0..s2, PS b0..b2 (DispatchPeakDetection cleans its own CS state).
				ID3D11ShaderResourceView* nullPsSRVs[7] = {};
				ctx->PSSetShaderResources(0, 7, nullPsSRVs);
				ID3D11SamplerState* nullSamplers[3] = {};
				ctx->PSSetSamplers(0, 3, nullSamplers);
				ID3D11Buffer* nullCBs[3] = {};
				ctx->PSSetConstantBuffers(0, 3, nullCBs);
			}
			ctx->VSSetShader(NULL, NULL, 0);
			ctx->PSSetShader(NULL, NULL, 0);
			if (prevGS) { ctx->GSSetShader(prevGS, NULL, 0); prevGS->Release(); }
			if (prevHS) { ctx->HSSetShader(prevHS, NULL, 0); prevHS->Release(); }
			if (prevDomainS) { ctx->DSSetShader(prevDomainS, NULL, 0); prevDomainS->Release(); }
			ID3D11Buffer* nullVB = NULL;
			UINT zero = 0;
			ctx->IASetInputLayout(NULL);
			ctx->IASetVertexBuffers(0, 1, &nullVB, &zero, &zero);
			ctx->OMSetRenderTargets(0, NULL, NULL);
			ctx->OMSetBlendState(prevBlend, prevBlendFactor, prevSampleMask);
			if (prevBlend) prevBlend->Release();
			ctx->RSSetState(prevRS);
			if (prevRS) prevRS->Release();
			ctx->OMSetDepthStencilState(prevDS, prevStencilRef);
			if (prevDS) prevDS->Release();
			ctx->RSSetViewports(prevNumViewports, prevNumViewports ? prevViewports : NULL);
			ctx->RSSetScissorRects(prevNumScissors, prevNumScissors ? prevScissors : NULL);
			ctx->IASetPrimitiveTopology(prevTopology);
			if (rtv) { rtv->Release(); rtv = NULL; }
		}
	  } stateGuard(deviceContext, renderTargetView, faldOn);

		// The frame source, fed with ALL of this present's dirty rects before anything reads it: the
		// peak detector below measures the whole frame, and a rect copied after an earlier rect was
		// drawn would read back pixels that draw already corrected wherever the two overlap.
		//  - FALD on: the layer's clean copy (updated in FaldUpdateClean above).
		//  - dynamic peak: this monitor's own source copy (PeakSourceUpdate), never the shared
		//    staging texture, which outside this present's rects holds other monitors' pixels.
		//  - otherwise: the shared staging texture; only the rects are read from it.
		HookPeakSlot* peakSlot = NULL;
		if (wantPeak)
			peakSlot = GetPeakSlot(tp->left, tp->top);
		HookPeakSlot* cleanSlot = peakSlot ? peakSlot : ((!faldOn && debandOn) ? GetCleanSourceSlot(monLeft, monTop) : NULL);
		ID3D11ShaderResourceView* srcSRV = NULL;
		float srcW = bbW, srcH = bbH;
		bool debandCleanReady = faldOn;
		if (faldOn) {
			srcSRV = FaldCleanSRV(faldMon);
		} else {
			if (cleanSlot) {
				const int slotLeft = peakSlot ? tp->left : monLeft;
				const int slotTop = peakSlot ? tp->top : monTop;
				srcSRV = PeakSourceUpdate(*cleanSlot, slotLeft, slotTop, backBuffer, newBackBufferDesc, rects, numRects);
				if (srcSRV && srcSRV == cleanSlot->srcSRV && cleanSlot->srcCover.Primed())
					debandCleanReady = true;
			}
			// Never run deband over shared staging texture[index] or an unprimed copy (prevents reading stale /
			// already-corrected backBuffer pixels outside dirty rects). PeakSourceUpdate already requested recompose.
			if (debandOn && !debandCleanReady) {
				extraFlags &= ~1u;
				debandOn = false;
				hasExtraModule = (extraFlags != 0u);
				hasLutOrTonemap = (hasLut || tmEnabled || mhcOn || hasExtraModule);
			}
			if (!srcSRV && hasLutOrTonemap) {
				const LONG maxW = (LONG)newBackBufferDesc.Width;
				const LONG maxH = (LONG)newBackBufferDesc.Height;
				for (int i = 0; i < numRects; i++)
				{
					const LONG l = rects[i].left > 0 ? rects[i].left : 0;
					const LONG t = rects[i].top > 0 ? rects[i].top : 0;
					const LONG r = rects[i].right < maxW ? rects[i].right : maxW;
					const LONG b = rects[i].bottom < maxH ? rects[i].bottom : maxH;
					if (r <= l || b <= t) continue;
					D3D11_BOX sourceRegion = { (UINT)l, (UINT)t, 0, (UINT)r, (UINT)b, 1 };
					deviceContext->CopySubresourceRegion((ID3D11Resource*)texture[index], 0, (UINT)l,
					                                     (UINT)t, 0, (ID3D11Resource*)backBuffer, 0, &sourceRegion);
				}
				srcSRV = textureView[index];
				srcW = (float)textureDesc[index].Width;
				srcH = (float)textureDesc[index].Height;
			}
		}

		// If deband was the only work and its clean copy isn't primed yet, skip shading this frame (the clean copy
		// was still updated above and recompose requested so it primes on the next full frame).
		if (!hasLutOrTonemap && !faldOn) {
			RecordMonitorTelemetry(monLeft, monTop, hasMonState ? &monStateCopy : NULL,
				(uint32_t)newBackBufferDesc.Format, (uint32_t)colorMode, (uint32_t)routingMethod,
				DWM_HOOK_BYPASS_NO_WORK, false, false);
			return false;
		}

		EXECUTE_WITH_LOG(device->CreateRenderTargetView((ID3D11Resource*)backBuffer, NULL, &renderTargetView))
		const D3D11_VIEWPORT d3d11_viewport(0.0f, 0.0f, bbW, bbH, 0.0f, 1.0f);
		deviceContext->RSSetViewports(1, &d3d11_viewport);

		// With FALD on, the LUT/tonemap pass renders into the layer's intermediate instead and the
		// FALD pixel pass writes the back buffer at the end. The back-buffer view is therefore kept
		// until then rather than released here.
		deviceContext->OMSetRenderTargets(1, faldOn ? &faldRTV : &renderTargetView, NULL);
		if (!faldOn) { renderTargetView->Release(); renderTargetView = NULL; }

		deviceContext->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
		deviceContext->IASetInputLayout(inputLayout);

		deviceContext->VSSetShader(vertexShader, NULL, 0);
		deviceContext->PSSetShader(pixelShader, NULL, 0);

		// Bind shader resources. With FALD on the source is the layer's clean copy of the composed
		// frame (the back buffer outside the dirty rects holds last frame's corrected output).
		deviceContext->PSSetShaderResources(0, 1, &srcSRV);
		if (hasLut)
			deviceContext->PSSetShaderResources(1, 1, &boundLut.srv);
		deviceContext->PSSetSamplers(0, 1, &samplerState);

		deviceContext->PSSetShaderResources(2, 1, &noiseTextureView);
		deviceContext->PSSetSamplers(1, 1, &noiseSamplerState);

		// PQ LUTs + linear sampler for tonemapping
		if (pqOetfSRV) deviceContext->PSSetShaderResources(3, 1, &pqOetfSRV);
		if (pqEotfSRV) deviceContext->PSSetShaderResources(4, 1, &pqEotfSRV);
		if (linearSamplerState) deviceContext->PSSetSamplers(2, 1, &linearSamplerState);

		// Live edit preview or standing MHC stage (b1 + t6). Bound to NULL otherwise: the shader then reads 0 = off.
		{
			ID3D11Buffer* mcb = mhcOn ? mhcBoundCB : NULL;
			ID3D11ShaderResourceView* msrv = mhcOn ? mhcBoundSRV : NULL;
			deviceContext->PSSetConstantBuffers(1, 1, &mcb);
			deviceContext->PSSetShaderResources(6, 1, &msrv);
		}

		// When FP16 debanding reads from the primed per-monitor clean copy, expand drawn dirty rects by 4 px
		// so pixels within the 3.5 px tap radius just outside a dirty rect also re-deband seamlessly against
		// the newly updated neighbor without ever double-correcting (the source is strictly the clean copy).
		struct tagRECT expandedRects[HOOK_MAX_BATCH_RECTS];
		const struct tagRECT* drawRects = rects;
		int drawNumRects = numRects;
		bool debandForceFullDraw = false;
		if (debandOn && debandCleanReady) {
			if (numRects <= HOOK_MAX_BATCH_RECTS) {
				const LONG maxW = (LONG)newBackBufferDesc.Width;
				const LONG maxH = (LONG)newBackBufferDesc.Height;
				for (int i = 0; i < numRects; i++) {
					if (rects[i].right <= rects[i].left || rects[i].bottom <= rects[i].top) {
						expandedRects[i] = { 0, 0, 0, 0 };
						continue;
					}
					const LONG mg = HOOK_DEBAND_MARGIN_PX;
					expandedRects[i].left   = (rects[i].left > mg) ? (rects[i].left - mg) : 0;
					expandedRects[i].top    = (rects[i].top > mg) ? (rects[i].top - mg) : 0;
					expandedRects[i].right  = (rects[i].right < maxW - mg) ? (rects[i].right + mg) : maxW;
					expandedRects[i].bottom = (rects[i].bottom < maxH - mg) ? (rects[i].bottom + mg) : maxH;
				}
				drawRects = expandedRects;
			} else {
				debandForceFullDraw = true;
			}
		}

		// Precompute constant buffer fields + dirty-rect summary BEFORE DispatchPeakDetection so the smoothing pass
		// receives the exact floorPQ (eliminating phantom moved=1 full-frame redraws below the floor) and the
		// complementary dirty-rect vertex count (eliminating 2x full-frame double-shading when moved=1).
		bool rectsCoversFull = false;
		const int validRectCount = AnalyzeDirtyRects(drawRects, drawNumRects, (LONG)newBackBufferDesc.Width, (LONG)newBackBufferDesc.Height, rectsCoversFull);
		if (debandForceFullDraw) rectsCoversFull = true;

		int dLevels = 255;
		if (newBackBufferDesc.Format == DXGI_FORMAT_R10G10B10A2_UNORM)
			dLevels = 1023;

		struct {
			int lutSize;
			int colorMode;
			int ditherLevels;
			int tonemapEnabled;
			int tonemapCurve;
			float tonemapTargetNits;
			float pqSourcePeak;
			float pqTargetPeak;
			int tonemapDynamic;
			int hasLut;
			float hdrDitherLsb;
			uint32_t featureFlags;
		} cb;
		static_assert(sizeof(cb) == 48, "Constant buffer size must match ByteWidth=48 in InitializeStuff");
		cb.lutSize = hasLut ? boundLut.size : 0;
		cb.colorMode = colorMode;
		cb.ditherLevels = dLevels;
		cb.tonemapEnabled = tmEnabled ? 1 : 0;
		cb.tonemapCurve = tmEnabled ? (int)tp->curve : 0;
		cb.tonemapTargetNits = tmEnabled ? tp->targetPeakNits : 1000.0f;
		cb.pqTargetPeak = tmEnabled ? tp->pqTargetPeak : 0.0f;
		cb.tonemapDynamic = (tmEnabled && tp->dynamicPeak) ? 1 : 0;
		if (tmEnabled && tp->dynamicPeak) {
			const bool raisedFloor = tp->curve == DWMHOOK_TONEMAP_BT2390 || tp->curve == DWMHOOK_TONEMAP_BT2446A;
			float floorNits = DlutDynamicPeakFloorNits(tp->targetPeakNits, raisedFloor);
			cb.pqSourcePeak = LinearToPQ(floorNits / 10000.0f);
		} else {
			cb.pqSourcePeak = tmEnabled ? tp->pqSourcePeak : 0.0f;
		}
		cb.hasLut = hasLut ? 1 : 0;
		const unsigned int activeLinkBpc = (hasMonState && monStateCopy.linkBpc > 0u) ? monStateCopy.linkBpc : 10u;
		cb.hdrDitherLsb = DlutHdrDitherLsb(colorMode == 1, hasLut || tmEnabled || mhcOn || ((extraFlags & 3u) != 0u), !g_hdrDitherOff, activeLinkBpc);
		cb.featureFlags = 0u;
		if (hasMonState) {
			if ((monStateCopy.policyFlags & DWM_HOOK_POLICY_ACM_WIDE_RESIDUAL) != 0u)   cb.featureFlags |= 1u;
			if ((monStateCopy.policyFlags & DWM_HOOK_POLICY_BT2390_CHROMA_SCALE) != 0u) cb.featureFlags |= 2u;
		}

		bool peakDispatched = false;
		if (peakSlot) {
			LARGE_INTEGER nowQpc = {}, freqQpc = {};
			QueryPerformanceCounter(&nowQpc);
			QueryPerformanceFrequency(&freqQpc);
			double dtSec = 0.0;
			if (peakSlot->lastDispatchQpc > 0 && freqQpc.QuadPart > 0 && nowQpc.QuadPart > peakSlot->lastDispatchQpc) {
				dtSec = (double)(nowQpc.QuadPart - peakSlot->lastDispatchQpc) / (double)freqQpc.QuadPart;
			}
			PeakParams pp = PeakParamsForDt(dtSec);
			pp.floorPQ = cb.pqSourcePeak;
			pp.rectVertCount = (!rectsCoversFull && validRectCount > 0 && validRectCount <= HOOK_MAX_BATCH_RECTS)
				? (uint32_t)(validRectCount * 6) : 0u;
			peakDispatched = DispatchPeakDetection(deviceContext, peakDetectCS, peakSmoothCS, peakCB, srcSRV,
				peakSlot->peakUAV, peakSlot->rawUAV, newBackBufferDesc.Width, newBackBufferDesc.Height,
				&pp, peakArgsUAV);
			if (peakDispatched) peakSlot->lastDispatchQpc = nowQpc.QuadPart;
			deviceContext->PSSetShaderResources(5, 1, &peakSlot->peakSRV);
		}

		// Diagnostic: log tonemap CB state only when values change FOR THIS MONITOR.
		// The previous-state must be per monitor: with two HDR panels at different
		// targets a single shared prev-state alternated on every Present and turned
		// this into a synchronous fopen/append/fclose inside DWM's present path on
		// every frame (see HANDOFF_HAGS_FLIPQUEUE_2026-09-06.md).
		if (tmEnabled) {
			struct TmDiagPrev { bool used; int left, top, curve; float pqSrc, pqTgt; };
			static TmDiagPrev prevByMon[MAX_DWM_HOOK_MONITORS] = {};
			TmDiagPrev* prev = NULL;
			for (int i = 0; i < MAX_DWM_HOOK_MONITORS; i++) {
				if (prevByMon[i].used && prevByMon[i].left == tp->left && prevByMon[i].top == tp->top) {
					prev = &prevByMon[i];
					break;
				}
			}
			if (!prev) {
				for (int i = 0; i < MAX_DWM_HOOK_MONITORS; i++) {
					if (!prevByMon[i].used) {
						prev = &prevByMon[i];
						prev->used = true;
						prev->left = tp->left;
						prev->top = tp->top;
						prev->curve = -1;
						prev->pqSrc = prev->pqTgt = -1.0f;
						break;
					}
				}
			}
			if (prev && (cb.tonemapCurve != prev->curve || cb.pqSourcePeak != prev->pqSrc || cb.pqTargetPeak != prev->pqTgt)) {
				prev->curve = cb.tonemapCurve;
				prev->pqSrc = cb.pqSourcePeak;
				prev->pqTgt = cb.pqTargetPeak;
				char diagMsg[256];
				snprintf(diagMsg, sizeof(diagMsg), "TM DIAG: tmEn=%d dyn=%d curve=%d pqSrc=%.4f pqTgt=%.4f tgtNits=%.0f srcNits=%.0f csOK=%d uavOK=%d",
					cb.tonemapEnabled, cb.tonemapDynamic, cb.tonemapCurve,
					cb.pqSourcePeak, cb.pqTargetPeak, cb.tonemapTargetNits,
					tp->sourcePeakNits, peakDetectCS ? 1 : 0, peakSlot ? 1 : 0);
				log_to_file(diagMsg);
			}
		}

		D3D11_MAPPED_SUBRESOURCE resource;
		EXECUTE_WITH_LOG(deviceContext->Map((ID3D11Resource*)constantBuffer, 0, D3D11_MAP_WRITE_DISCARD, 0,
			&resource))
		memcpy(resource.pData, &cb, sizeof(cb));
		deviceContext->Unmap((ID3D11Resource*)constantBuffer, 0);

		deviceContext->PSSetConstantBuffers(0, 1, &constantBuffer);

		// CP5 b2 ExtraParams: bind NULL when all modules are off (zero Map/Unmap overhead on normal frames).
		struct HookExtraCB {
			float warmthRow0[4];
			float warmthRow1[4];
			float warmthRow2[4];
			uint32_t extraFlags;
			float extraTargetNits;
			float extraMaxU;
			float extraMaxV;
			float extraSdrWhiteNits;
			float extraPad[3];
		};
		static_assert(sizeof(HookExtraCB) == 80, "HookExtraCB must match ByteWidth=80 in InitializeStuff");
		HookExtraCB ecb = {};
		if (hasExtraModule && extraConstantBuffer) {
			const float* wm = monStateCopy.warmthMatrix;
			bool wmOk = true;
			float maxAbs = 0.0f;
			for (int k = 0; k < 9; k++) {
				if (!std::isfinite(wm[k])) { wmOk = false; break; }
				const float a = fabsf(wm[k]);
				if (a > maxAbs) maxAbs = a;
			}
			if (wmOk) {
				const float det =
					wm[0] * (wm[4] * wm[8] - wm[5] * wm[7]) -
					wm[1] * (wm[3] * wm[8] - wm[5] * wm[6]) +
					wm[2] * (wm[3] * wm[7] - wm[4] * wm[6]);
				if (!(maxAbs > 1e-3f && std::isfinite(det) && fabsf(det) > 1e-3f)) wmOk = false;
			}
			if (wmOk) {
				ecb.warmthRow0[0] = wm[0]; ecb.warmthRow0[1] = wm[1]; ecb.warmthRow0[2] = wm[2];
				ecb.warmthRow1[0] = wm[3]; ecb.warmthRow1[1] = wm[4]; ecb.warmthRow1[2] = wm[5];
				ecb.warmthRow2[0] = wm[6]; ecb.warmthRow2[1] = wm[7]; ecb.warmthRow2[2] = wm[8];
			} else {
				ecb.warmthRow0[0] = 1.0f; ecb.warmthRow1[1] = 1.0f; ecb.warmthRow2[2] = 1.0f;
			}
			ecb.warmthRow0[3] = extraDebandStrength;
			ecb.warmthRow1[3] = (srcW > 0.0f) ? (1.0f / srcW) : 0.0f;
			ecb.warmthRow2[3] = (srcH > 0.0f) ? (1.0f / srcH) : 0.0f;
			ecb.extraFlags = extraFlags;
			ecb.extraTargetNits = (tp && tp->targetPeakNits > 0.0f) ? tp->targetPeakNits : 1000.0f;
			ecb.extraMaxU = (srcW > 0.0f) ? ((bbW - 0.5f) / srcW) : 1.0f;
			ecb.extraMaxV = (srcH > 0.0f) ? ((bbH - 0.5f) / srcH) : 1.0f;
			ecb.extraSdrWhiteNits = (hasMonState && std::isfinite(monStateCopy.sdrWhiteNits) && monStateCopy.sdrWhiteNits >= 40.0f)
				? monStateCopy.sdrWhiteNits : 80.0f;
			D3D11_MAPPED_SUBRESOURCE extraRes;
			EXECUTE_WITH_LOG(deviceContext->Map((ID3D11Resource*)extraConstantBuffer, 0, D3D11_MAP_WRITE_DISCARD, 0,
				&extraRes))
			memcpy(extraRes.pData, &ecb, sizeof(ecb));
			deviceContext->Unmap((ID3D11Resource*)extraConstantBuffer, 0);
			deviceContext->PSSetConstantBuffers(2, 1, &extraConstantBuffer);
		} else {
			ID3D11Buffer* nullExtra = NULL;
			deviceContext->PSSetConstantBuffers(2, 1, &nullExtra);
		}

		// The FALD layer reads the whole frame: one zone's content changes the correction of pixels
		// far outside any dirty rect. So when the layer is on, this context gives up dirty-rect
		// rendering — the LUT/tonemap pass draws the full frame from the layer's clean source (already
		// updated from this present's dirty rects in FaldUpdateClean), never from the back buffer.
		// What the pass makes of the clean copy (hook_fald.h FaldRun lutPassKey): no pass = the copy itself; a LUT /
		// static tone map = its constant buffer and cube (both fixed between their changes; the noise and PQ tables
		// never change); the DYNAMIC peak = the same, with the peak's own movement decided on the GPU per present (the
		// smoothing pass's draw arguments, peakArgsBuf: the full-frame quad below and the layer's "the frame changed
		// everywhere" word) — the owner's tone map is dynamic, and a key of 0 there never engaged the change-driven path
		// (2026-10-22); the live edit preview varies on its own: 0 = unknown.
		unsigned long long faldLutPassKey = 0;
		if (faldOn) {
			if (!hasLutOrTonemap) {
				faldLutPassKey = 0x9E3779B97F4A7C15ull;
			} else if (!mhcOn && (!peakSlot || peakArgsBuf)) {
				faldLutPassKey = 1469598103934665603ull;
				const unsigned char* kb = (const unsigned char*)&cb;
				for (size_t i = 0; i < sizeof(cb); i++) { faldLutPassKey ^= kb[i]; faldLutPassKey *= 1099511628211ull; }
				if (hasExtraModule) {
					const unsigned char* eb = (const unsigned char*)&ecb;
					for (size_t i = 0; i < sizeof(ecb); i++) { faldLutPassKey ^= eb[i]; faldLutPassKey *= 1099511628211ull; }
				}
				const uintptr_t lp = hasLut ? boundLut.cacheKey : 0u;
				for (int i = 0; i < 8; i++) { faldLutPassKey ^= (lp >> (8 * i)) & 0xFFu; faldLutPassKey *= 1099511628211ull; }
				if (faldLutPassKey == 0 || faldLutPassKey == ~0ull) faldLutPassKey = 1;
			}
		}
		// The change-driven path (hook_fald.h FaldPlanPartial): with the same LUT pass on a complete intermediate, only
		// this present's rects are drawn into it (the rest of it IS the previous frame through the same pass) and the
		// layer recomputes only the zones they touch.
		const bool faldPartial = faldOn && FaldPlanPartial(faldMon, faldLutPassKey);
		if (faldOn)
		{
			if (hasLutOrTonemap)
			{
				struct tagRECT fullFrame = { 0, 0, (LONG)newBackBufferDesc.Width, (LONG)newBackBufferDesc.Height };
				if (faldPartial && !rectsCoversFull)
				{
					// Dynamic peak: full frame iff moved (slot 0), complementary dirty rects iff NOT moved (slot 16) —
					// guarantees zero double-shading while keeping both passes 100% GPU-decided with no readback.
					if (peakSlot && peakArgsBuf && peakDispatched)
					{
						deviceContext->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
						SetRectangleTex(&fullFrame, bbW, bbH, bbW, bbH);
						deviceContext->DrawInstancedIndirect(peakArgsBuf, 0);
						if (validRectCount > 0 && validRectCount <= HOOK_MAX_BATCH_RECTS) {
							int cursor = 0;
							if (UploadRectBatch(drawRects, drawNumRects, cursor, bbW, bbH, bbW, bbH) > 0)
								deviceContext->DrawInstancedIndirect(peakArgsBuf, PEAK_ARGS_RECTS_OFFSET);
						} else if (validRectCount > HOOK_MAX_BATCH_RECTS) {
							DrawRectsBatched(drawRects, drawNumRects, bbW, bbH, bbW, bbH);
						}
					}
					else
					{
						DrawRectsBatched(drawRects, drawNumRects, bbW, bbH, bbW, bbH);
					}
				}
				else
				{
					DrawRectangleTex(&fullFrame, bbW, bbH, bbW, bbH);
				}
			}
		}
		else
		{
			struct tagRECT fullFrame = { 0, 0, (LONG)newBackBufferDesc.Width, (LONG)newBackBufferDesc.Height };
			if (rectsCoversFull)
			{
				// A dirty rect already covers the entire back buffer (e.g. fullscreen HDR video/game):
				// shade once instead of running DrawInstancedIndirect + dirty rects back-to-back (2x cost).
				DrawRectangleTex(&fullFrame, bbW, bbH, srcW, srcH);
			}
			else if (peakSlot && peakArgsBuf && peakDispatched && srcSRV == peakSlot->srcSRV && peakSlot->srcCover.Primed())
			{
				deviceContext->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
				SetRectangleTex(&fullFrame, bbW, bbH, srcW, srcH);
				deviceContext->DrawInstancedIndirect(peakArgsBuf, 0);
				if (validRectCount > 0 && validRectCount <= HOOK_MAX_BATCH_RECTS) {
					int cursor = 0;
					if (UploadRectBatch(drawRects, drawNumRects, cursor, bbW, bbH, srcW, srcH) > 0)
						deviceContext->DrawInstancedIndirect(peakArgsBuf, PEAK_ARGS_RECTS_OFFSET);
				} else if (validRectCount > HOOK_MAX_BATCH_RECTS) {
					DrawRectsBatched(drawRects, drawNumRects, bbW, bbH, srcW, srcH);
				}
			}
			else
			{
				DrawRectsBatched(drawRects, drawNumRects, bbW, bbH, srcW, srcH);
			}
		}

		if (faldOn)
		{
			deviceContext->OMSetRenderTargets(0, NULL, NULL);
			const LONG kz = DWM_HOOK_FALD_KICK_ZONE_PX;
			const LONG bw = (LONG)newBackBufferDesc.Width, bh = (LONG)newBackBufferDesc.Height;
			bool newContent = false;
			for (int i = 0; i < numRects && !newContent; i++) {
				const RECT& rc = rects[i];
				const bool inLeft = rc.right <= kz, inRight = rc.left >= bw - kz;
				const bool inTop = rc.bottom <= kz, inBottom = rc.top >= bh - kz;
				if (!((inLeft || inRight) && (inTop || inBottom))) newContent = true;
			}
			if (FaldRun(faldMon, renderTargetView, newContent, faldLutPassKey,
			            (peakSlot && peakArgsBuf) ? peakArgsBuf : NULL, PEAK_ARGS_MOVED_OFFSET, !hasLutOrTonemap))
			{
				stateGuard.faldAlreadyUnbound = true;  // FaldRun already called FaldUnbindAll()
			}
			else
			{
				ID3D11Texture2D* fallbackSrc = hasLutOrTonemap ? FaldIntermediateTexture(faldMon) : FaldCleanTexture(faldMon);
				if (fallbackSrc)
					deviceContext->CopyResource((ID3D11Resource*)backBuffer, (ID3D11Resource*)fallbackSrc);
			}
			renderTargetView->Release();
			renderTargetView = NULL;
		}
	}

	// Live edit preview: acknowledged only once a present of the previewed monitor has drawn it (atomic release write).
	if (mhcPreviewOn && mhcPreviewAckGen != 0 && s_mhcView && s_mhcView->ackGen != mhcPreviewAckGen)
		InterlockedExchange((volatile LONG*)&s_mhcView->ackGen, (LONG)mhcPreviewAckGen);
	// A standing stage likewise, per slot: the snapshotted entry content this present drew.
	if (mhcStandSlot >= 0 && mhcStandContentGen != 0 && s_standView &&
	    s_standView->ackGen[mhcStandSlot] != mhcStandContentGen)
		InterlockedExchange((volatile LONG*)&s_standView->ackGen[mhcStandSlot], (LONG)mhcStandContentGen);

	RecordMonitorTelemetry(monLeft, monTop, hasMonState ? &monStateCopy : NULL,
		(uint32_t)newBackBufferDesc.Format, (uint32_t)colorMode, (uint32_t)routingMethod,
		DWM_HOOK_BYPASS_NONE, hasLutOrTonemap, faldOn);

	return hasLutOrTonemap || faldOn;  // Only report active when backbuffer was actually modified
}

bool ApplyLUT(void* cOverlayContext, IDXGISwapChain* swapChain, struct tagRECT* rects, int numRects)
{
	try
	{
		// Cache monitor position for this context via swapchain output (25H2: context has no position data)
		{
			bool alreadyCached = false;
			for (int c = 0; c < s_numCachedContexts; c++) {
				if (s_cachedContexts[c] == cOverlayContext) { alreadyCached = true; break; }
			}
			if (!alreadyCached) {
				IDXGIOutput* output = NULL;
				if (SUCCEEDED(swapChain->GetContainingOutput(&output))) {
					DXGI_OUTPUT_DESC desc;
					if (SUCCEEDED(output->GetDesc(&desc))) {
						CacheContextPositionEx(cOverlayContext, desc.DesktopCoordinates.left, desc.DesktopCoordinates.top, CTXPOS_LEGACY);
						char msg[256];
						snprintf(msg, sizeof(msg), "Cached context %p position from swapchain: (%ld,%ld) %ldx%ld",
							cOverlayContext, desc.DesktopCoordinates.left, desc.DesktopCoordinates.top,
							desc.DesktopCoordinates.right - desc.DesktopCoordinates.left,
							desc.DesktopCoordinates.bottom - desc.DesktopCoordinates.top);
						log_to_file(msg);
						MonitorHdrState mons[16] = {};
						int numMons = 0;
						AcquireSRWLockShared(&g_hookStateLock);
						numMons = (g_numMonitorHdrStates >= 0 && g_numMonitorHdrStates <= 16) ? g_numMonitorHdrStates : 0;
						if (numMons > 0) memcpy(mons, g_monitorHdrStates, (size_t)numMons * sizeof(MonitorHdrState));
						ReleaseSRWLockShared(&g_hookStateLock);
						RequestAsyncRoutingSave(true, mons, numMons);
					}
					output->Release();
				} else {
					char msg[128];
					snprintf(msg, sizeof(msg), "GetContainingOutput failed for context %p", cOverlayContext);
					log_to_file(msg);
				}
				if (s_numCachedContexts >= 16) {
					for (int k = 1; k < 16; k++) s_cachedContexts[k - 1] = s_cachedContexts[k];
					s_numCachedContexts = 15;
				}
				s_cachedContexts[s_numCachedContexts++] = cOverlayContext;
			}
		}

		if (!device)
		{
			if (s_initFailed) return false;   // off until the next injection (HookEnsureInitialized)
			LOG_ONLY_ONCE("Initializing stuff in ApplyLUT")
			ID3D11Device* dev = NULL;
			EXECUTE_WITH_LOG(swapChain->GetDevice(IID_ID3D11Device, (void**)&dev))
			const bool ready = HookEnsureInitialized(dev);
			if (dev) dev->Release();
			if (!ready) return false;
		}
		LOG_ONLY_ONCE("Init done, continuing with LUT application")

		ID3D11Texture2D* backBuffer = NULL;
		EXECUTE_WITH_LOG(swapChain->GetBuffer(0, IID_ID3D11Texture2D, (void**)&backBuffer))
		ComReleaseGuard bbGuard(backBuffer);

		return RenderLUT(cOverlayContext, backBuffer, rects, numRects);
	}
	catch (std::exception& ex)
	{
		MarkContextCopiesStale(cOverlayContext);   // the rects may not have reached the clean copies
		std::stringstream ex_message;
		ex_message << "Exception caught at line " << __LINE__ << ": " << ex.what() << std::endl;
		log_to_file(ex_message.str().c_str());
		return false;
	}
	catch (...)
	{
		MarkContextCopiesStale(cOverlayContext);   // the rects may not have reached the clean copies
		std::stringstream ex_message;
		ex_message << "Exception caught at line " << __LINE__ << std::endl;
		log_to_file(ex_message.str().c_str());
		return false;
	}
}



// ---------------------------------------------------------------------------
// Provisional (replacement) contexts — liveness evidence
// ---------------------------------------------------------------------------
// A twin context that arrived while every candidate position was held is a replacement for a
// context DWM destroyed. The dead one never presents again; the survivor keeps presenting. So:
//   * the provisional's position shows a SETTLED holder presenting after the provisional
//     arrived  => it is misplaced: move it to a candidate position whose holders have all been
//     silent since (none => a genuine extra context; it stays put);
//   * every OTHER candidate position has presented since, its own has stayed silent for
//     ROUTING_SETTLE_MS => settled: the silent holders are dead (evicted, pins dropped) and the
//     context becomes `replaced` — a deterministic assignment, persisted as a pin. It still
//     lowers `confirmed`: the meter is the only witness that the inference was right.
// An idle monitor may not compose for a while, which is what the settle window is for; a
// wrong guess is corrected the first time the survivor presents (a frame or two).
static const unsigned long long ROUTING_SETTLE_MS = 1000;
static bool g_anyProvisional = false;

// Index of a settled (non-provisional) cached context at (l,t) other than `self`, or -1.
static int SettledHolderAt(int l, int t, void* self) {
	for (int i = 0; i < g_numContextPosCache; i++) {
		const ContextPositionCache& e = g_contextPosCache[i];
		if (e.context != self && !e.provisional && e.left == l && e.top == t) return i;
	}
	return -1;
}

static bool ProvisionalAt(int l, int t, void* self) {
	for (int i = 0; i < g_numContextPosCache; i++) {
		const ContextPositionCache& e = g_contextPosCache[i];
		if (e.context != self && e.provisional && e.left == l && e.top == t) return true;
	}
	return false;
}

// Newest present serial among settled holders of (l,t) other than `self`; 0 when none.
static unsigned long long NewestSettledPresentAt(int l, int t, void* self) {
	unsigned long long newest = 0;
	for (int i = 0; i < g_numContextPosCache; i++) {
		const ContextPositionCache& e = g_contextPosCache[i];
		if (e.context != self && !e.provisional && e.left == l && e.top == t && e.lastPresentSerial > newest)
			newest = e.lastPresentSerial;
	}
	return newest;
}

static void DropRoutingPin(void* context) {
	int w = 0;
	for (int p = 0; p < g_numRoutingPins; p++)
		if (g_routingPins[p].context != context) g_routingPins[w++] = g_routingPins[p];
	g_numRoutingPins = w;
}

static void ResolveProvisionalContexts(const MonitorHdrState* mons, int numMons) {
	bool any = false;
	for (int i = 0; i < g_numContextPosCache; i++) {
		ContextPositionCache& e = g_contextPosCache[i];
		if (!e.provisional) continue;
		any = true;
		const unsigned long long since = e.firstSeenSerial;
		char msg[256];

		if (NewestSettledPresentAt(e.left, e.top, e.context) > since) {
			int best = -1;
			unsigned long long bestLast = ULLONG_MAX;
			for (int m = 0; m < numMons; m++) {
				const MonitorHdrState& ms = mons[m];
				if (ms.width != e.candW || ms.height != e.candH || ms.bpc != e.candBpc) continue;
				if (ms.left == e.left && ms.top == e.top) continue;
				if (ProvisionalAt(ms.left, ms.top, e.context)) continue;
				unsigned long long last = NewestSettledPresentAt(ms.left, ms.top, e.context);
				if (last > since) continue;
				if (last < bestLast) { bestLast = last; best = m; }
			}
			if (best >= 0) {
				snprintf(msg, sizeof(msg), "routing: provisional ctx %p misplaced at (%d,%d) (holder alive) - moved to (%d,%d)",
					e.context, e.left, e.top, mons[best].left, mons[best].top);
				log_to_file(msg);
				AcquireSRWLockExclusive(&g_contextPosCacheLock);
				e.left = mons[best].left;
				e.top = mons[best].top;
				e.placedTick = GetTickCount64();
				ReleaseSRWLockExclusive(&g_contextPosCacheLock);
				RequestAsyncRoutingSave(true, mons, numMons);
				break;
			}
			continue;
		}

		bool othersAlive = true, anyOther = false;
		for (int m = 0; m < numMons; m++) {
			const MonitorHdrState& ms = mons[m];
			if (ms.width != e.candW || ms.height != e.candH || ms.bpc != e.candBpc) continue;
			if (ms.left == e.left && ms.top == e.top) continue;
			anyOther = true;
			if (NewestSettledPresentAt(ms.left, ms.top, e.context) <= since) { othersAlive = false; break; }
		}
		if (!anyOther || !othersAlive) continue;
		if (GetTickCount64() - e.placedTick < ROUTING_SETTLE_MS) continue;

		void* self = e.context;
		int l = e.left, t = e.top;
		for (int j = 0; j < g_numContextPosCache; ) {
			const ContextPositionCache& h = g_contextPosCache[j];
			if (h.context != self && !h.provisional && h.method != CTXPOS_IDENTITY && h.left == l && h.top == t) {
				snprintf(msg, sizeof(msg), "routing: ctx %p at (%d,%d) silent while its twin kept presenting - dead, evicted (replaced by %p)",
					h.context, l, t, self);
				log_to_file(msg);
				DropRoutingPin(h.context);
				EvictContext(j);
			} else {
				j++;
			}
		}
		int k = FindCacheIndex(self);
		if (k >= 0) {
			AcquireSRWLockExclusive(&g_contextPosCacheLock);
			g_contextPosCache[k].provisional = false;
			g_contextPosCache[k].method = CTXPOS_REPLACED;
			ReleaseSRWLockExclusive(&g_contextPosCacheLock);
		}
		snprintf(msg, sizeof(msg), "routing: provisional ctx %p settled at (%d,%d) as replacement", self, l, t);
		log_to_file(msg);
		g_routingRolled = true;
		g_routingConfirmed = false;
		RequestAsyncRoutingSave(false, mons, numMons);
		break;
	}
	g_anyProvisional = any;
}

// ---------------------------------------------------------------------------
// Identity beacon — positive twin identification
// ---------------------------------------------------------------------------
// While the host shows its beacon windows (one solid colour per monitor at the top-left corner,
// DwmHookBeaconRGB), copy that corner of the context's back buffer into a tiny staging texture
// and read it back on the NEXT present with DO_NOT_WAIT — never a GPU sync in DWM's present
// path. A recognised colour names the monitor outright: no order, no pin, no liveness
// inference, and it survives reboots because the host runs a session after every injection.
// Once per context per beacon generation; a context whose corner never shows a beacon colour
// (secure desktop, the corner not composed) keeps its other assignment. Cost while active: one
// beaconSize^2 CopySubresourceRegion per present per unidentified twin context; nothing when off.
BeaconColor g_beaconColors[16] = {};
int g_numBeaconColors = 0;
unsigned int g_beaconActive = 0, g_beaconGeneration = 0, g_beaconSize = 0;
unsigned int g_hdrDitherOff = 0;  // host's HDR output dither kill switch (DwmHookSharedConfig::hdrDitherOff)

struct BeaconProbe {
	void* context;
	ID3D11Texture2D* staging;
	DXGI_FORMAT format;
	unsigned int size;
	bool pending;          // a copy is in flight; Map on the next present
	unsigned int gen;      // generation the pending copy belongs to
};
static BeaconProbe g_beaconProbes[16] = {};
static int g_numBeaconProbes = 0;

void ReleaseBeaconProbes() {
	for (int i = 0; i < g_numBeaconProbes; i++) RELEASE_IF_NOT_NULL(g_beaconProbes[i].staging)
	g_numBeaconProbes = 0;
}

static float HalfToFloat(unsigned short h) {
	unsigned int sign = (h >> 15) & 1, exp = (h >> 10) & 0x1F, mant = h & 0x3FF, f;
	if (exp == 0) {
		if (mant == 0) {
			f = sign << 31;
		} else {
			exp = 113;
			while (!(mant & 0x400)) { mant <<= 1; exp--; }
			mant &= 0x3FF;
			f = (sign << 31) | (exp << 23) | (mant << 13);
		}
	} else if (exp == 31) {
		f = (sign << 31) | 0x7F800000u | (mant << 13);
	} else {
		f = (sign << 31) | ((exp + 112) << 23) | (mant << 13);
	}
	float out;
	memcpy(&out, &f, sizeof(out));
	return out;
}

// Average the staging pixels into RGB on a 0..1-ish scale (UNORM normalised; FP16 as stored).
static bool ReadBeaconSample(const D3D11_MAPPED_SUBRESOURCE& m, DXGI_FORMAT fmt, unsigned int size,
                             float& r, float& g, float& b) {
	double sr = 0, sg = 0, sb = 0;
	unsigned int n = 0;
	for (unsigned int y = 0; y < size; y++) {
		const unsigned char* row = (const unsigned char*)m.pData + (size_t)y * m.RowPitch;
		for (unsigned int x = 0; x < size; x++, n++) {
			switch (fmt) {
			case DXGI_FORMAT_B8G8R8A8_UNORM:
			case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
				sb += row[x * 4 + 0] / 255.0; sg += row[x * 4 + 1] / 255.0; sr += row[x * 4 + 2] / 255.0;
				break;
			case DXGI_FORMAT_R8G8B8A8_UNORM:
			case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
				sr += row[x * 4 + 0] / 255.0; sg += row[x * 4 + 1] / 255.0; sb += row[x * 4 + 2] / 255.0;
				break;
			case DXGI_FORMAT_R10G10B10A2_UNORM: {
				unsigned int v;
				memcpy(&v, row + x * 4, 4);
				sr += (v & 0x3FF) / 1023.0; sg += ((v >> 10) & 0x3FF) / 1023.0; sb += ((v >> 20) & 0x3FF) / 1023.0;
				break;
			}
			case DXGI_FORMAT_R16G16B16A16_FLOAT: {
				unsigned short hv[3];
				memcpy(hv, row + x * 8, 6);
				sr += HalfToFloat(hv[0]); sg += HalfToFloat(hv[1]); sb += HalfToFloat(hv[2]);
				break;
			}
			default:
				return false;
			}
		}
	}
	if (n == 0) return false;
	r = (float)(sr / n);
	g = (float)(sg / n);
	b = (float)(sb / n);
	return true;
}

static void ApplyBeaconIdentity(int ci, int left, int top, unsigned int id, float r, float g, float b,
                                unsigned int beaconGen, const MonitorHdrState* mons, int numMons) {
	ContextPositionCache& e = g_contextPosCache[ci];
	bool moved = (e.left != left || e.top != top);
	char msg[256];
	for (int j = 0; j < g_numContextPosCache; j++) {
		ContextPositionCache& h = g_contextPosCache[j];
		if (j == ci || h.provisional || h.method == CTXPOS_IDENTITY || h.left != left || h.top != top) continue;
		snprintf(msg, sizeof(msg), "beacon: ctx %p held (%d,%d) but ctx %p shows its beacon - demoted to provisional",
			h.context, left, top, e.context);
		log_to_file(msg);
		AcquireSRWLockExclusive(&g_contextPosCacheLock);
		h.provisional = true;
		h.method = CTXPOS_PROVISIONAL;
		h.placedTick = GetTickCount64();
		ReleaseSRWLockExclusive(&g_contextPosCacheLock);
		g_anyProvisional = true;
	}
	AcquireSRWLockExclusive(&g_contextPosCacheLock);
	e.left = left;
	e.top = top;
	e.provisional = false;
	e.method = CTXPOS_BEACON;
	e.beaconGen = beaconGen;
	e.placedTick = GetTickCount64();
	ReleaseSRWLockExclusive(&g_contextPosCacheLock);
	snprintf(msg, sizeof(msg), "beacon: ctx %p identified as (%d,%d) colour %u (rgb %.3f %.3f %.3f)%s",
		e.context, left, top, id, r, g, b, moved ? " - REASSIGNED" : "");
	log_to_file(msg);
	if (moved) {
		g_routingRolled = true;
		g_routingConfirmed = false;
	}
	RequestAsyncRoutingSave(!moved, mons, numMons);
}

static void ProbeBeacon(void* ctx, ID3D11Texture2D* backBuffer,
                        const MonitorHdrState* mons, int numMons,
                        const BeaconColor* beaconColors, int numBeaconColors,
                        unsigned int beaconGen, unsigned int beaconSize) {
	int ci = FindCacheIndex(ctx);
	if (ci < 0) return;
	if (g_contextPosCache[ci].method == CTXPOS_IDENTITY) return;
	if (g_contextPosCache[ci].candW == 0) return;
	if (g_contextPosCache[ci].beaconGen == beaconGen) return;
	if (!device || !deviceContext) return;

	D3D11_TEXTURE2D_DESC bb;
	backBuffer->GetDesc(&bb);
	unsigned int size = beaconSize;
	if (size < 1) size = 1;
	if (size > 32) size = 32;
	if (size > bb.Width || size > bb.Height) return;

	int pi = -1;
	for (int i = 0; i < g_numBeaconProbes; i++)
		if (g_beaconProbes[i].context == ctx) { pi = i; break; }
	if (pi < 0) {
		if (g_numBeaconProbes >= 16) {
			int victim = 0;
			for (int k = 0; k < g_numBeaconProbes; k++) {
				if (FindCacheIndex(g_beaconProbes[k].context) < 0) { victim = k; break; }
			}
			RELEASE_IF_NOT_NULL(g_beaconProbes[victim].staging)
			for (int k = victim + 1; k < g_numBeaconProbes; k++) g_beaconProbes[k - 1] = g_beaconProbes[k];
			g_numBeaconProbes--;
		}
		pi = g_numBeaconProbes++;
		g_beaconProbes[pi] = {};
		g_beaconProbes[pi].context = ctx;
	}
	BeaconProbe& p = g_beaconProbes[pi];
	if (p.staging && (p.format != bb.Format || p.size != size)) {
		p.staging->Release();
		p.staging = NULL;
		p.pending = false;
	}
	if (!p.staging) {
		D3D11_TEXTURE2D_DESC sd = {};
		sd.Width = size;
		sd.Height = size;
		sd.MipLevels = 1;
		sd.ArraySize = 1;
		sd.Format = bb.Format;
		sd.SampleDesc.Count = 1;
		sd.Usage = D3D11_USAGE_STAGING;
		sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
		if (FAILED(device->CreateTexture2D(&sd, NULL, &p.staging)) || !p.staging) {
			p.staging = NULL;
			LOG_ONLY_ONCE("beacon: staging texture creation failed - beacon identification unavailable")
			return;
		}
		p.format = bb.Format;
		p.size = size;
		p.pending = false;
	}

	if (p.pending && p.gen == beaconGen) {
		D3D11_MAPPED_SUBRESOURCE m = {};
		HRESULT hr = deviceContext->Map(p.staging, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m);
		if (hr == DXGI_ERROR_WAS_STILL_DRAWING) return;
		p.pending = false;
		if (FAILED(hr)) return;
		float r = 0, g = 0, b = 0;
		bool ok = ReadBeaconSample(m, p.format, p.size, r, g, b);
		deviceContext->Unmap(p.staging, 0);
		if (ok) {
			unsigned int id = DwmHookBeaconClassify(r, g, b, 0.15f);
			if (id) {
				const ContextPositionCache& e = g_contextPosCache[ci];
				for (int mi = 0; mi < numMons; mi++) {
					const MonitorHdrState& ms = mons[mi];
					if (ms.width != e.candW || ms.height != e.candH || ms.bpc != e.candBpc) continue;
					unsigned int cid = 0;
					for (int bi = 0; bi < numBeaconColors; bi++) {
						if (beaconColors[bi].left == ms.left && beaconColors[bi].top == ms.top) {
							cid = beaconColors[bi].colorId; break;
						}
					}
					if (cid != id) continue;
					ApplyBeaconIdentity(ci, ms.left, ms.top, id, r, g, b, beaconGen, mons, numMons);
					return;
				}
			}
		}
	}

	D3D11_BOX box = { 0, 0, 0, size, size, 1 };
	deviceContext->CopySubresourceRegion(p.staging, 0, 0, 0, 0, backBuffer, 0, &box);
	p.pending = true;
	p.gen = beaconGen;
}

bool ApplyLUTDirect(void* cOverlayContext, ID3D11Texture2D* backBuffer, struct tagRECT* rects, int numRects,
                    const MonitorVidPnIdentity* scId)
{
	try
	{
		if (!device)
		{
			if (s_initFailed) return false;   // off until the next injection (HookEnsureInitialized)
			LOG_ONLY_ONCE("Initializing from texture device (25H2)")
			ID3D11Device* dev = NULL;
			backBuffer->GetDevice(&dev);
			const bool ready = HookEnsureInitialized(dev);
			if (dev) dev->Release();
			if (!ready) return false;
		}

		// Multi-GPU, TDR, and DRM guard BEFORE ProbeBeacon and RenderLUT so a foreign-device or protected
		// back buffer never touches deviceContext (e.g. CopySubresourceRegion into a CPU staging texture).
		D3D11_TEXTURE2D_DESC guardDesc;
		backBuffer->GetDesc(&guardDesc);
		{
			ID3D11Device* bbDev = NULL;
			backBuffer->GetDevice(&bbDev);
			const bool sameDev = (bbDev == device);
			if (bbDev) bbDev->Release();
			if (!sameDev) {
				const HRESULT removedHr = device->GetDeviceRemovedReason();
				if (removedHr != S_OK) {
					char msg[160];
					snprintf(msg, sizeof(msg), "D3D11 device removed/reset (TDR, hr=0x%08X) in ApplyLUTDirect — requesting watchdog re-injection",
						(unsigned)removedHr);
					log_to_file(msg);
					s_initFailed = true;
				} else {
					LOG_ONLY_ONCE("Skipping backBuffer from secondary GPU adapter (foreign ID3D11Device) in ApplyLUTDirect")
				}
				MarkContextCopiesStale(cOverlayContext);
				RecordContextBypassTelemetry(cOverlayContext, (uint32_t)guardDesc.Format, DWM_HOOK_BYPASS_FOREIGN_DEV);
				return false;
			}
			if (guardDesc.MiscFlags & (D3D11_RESOURCE_MISC_HW_PROTECTED | D3D11_RESOURCE_MISC_RESTRICTED_CONTENT)) {
				static bool s_loggedDirectProt = false;
				if (!s_loggedDirectProt) {
					s_loggedDirectProt = true;
					char msg[128];
					snprintf(msg, sizeof(msg), "Skipping hardware-protected/restricted backBuffer in ApplyLUTDirect (MiscFlags=0x%X)",
						(unsigned)guardDesc.MiscFlags);
					log_to_file(msg);
				}
				MarkContextCopiesStale(cOverlayContext);
				RecordContextBypassTelemetry(cOverlayContext, (uint32_t)guardDesc.Format, DWM_HOOK_BYPASS_PROTECTED);
				return false;
			}
		}

		// Snapshot monitor & beacon state under g_hookStateLock so UpdateLocalTonemapFromShared cannot tear reads.
		MonitorHdrState monSnap[16] = {};
		int numMonSnap = 0;
		BeaconColor beaconSnap[16] = {};
		int numBeaconSnap = 0;
		unsigned int beaconActiveSnap = 0, beaconGenSnap = 0, beaconSizeSnap = 0;
		{
			AcquireSRWLockShared(&g_hookStateLock);
			numMonSnap = (g_numMonitorHdrStates >= 0 && g_numMonitorHdrStates <= 16) ? g_numMonitorHdrStates : 0;
			if (numMonSnap > 0) memcpy(monSnap, g_monitorHdrStates, (size_t)numMonSnap * sizeof(MonitorHdrState));
			beaconActiveSnap = g_beaconActive;
			beaconGenSnap = g_beaconGeneration;
			beaconSizeSnap = g_beaconSize;
			if (beaconActiveSnap) {
				numBeaconSnap = (g_numBeaconColors >= 0 && g_numBeaconColors <= 16) ? g_numBeaconColors : 0;
				if (numBeaconSnap > 0) memcpy(beaconSnap, g_beaconColors, (size_t)numBeaconSnap * sizeof(BeaconColor));
			}
			ReleaseSRWLockShared(&g_hookStateLock);
		}

		// 25H2: resolve this context's monitor position.
		// Priority 1 (CP2 deterministic identity): match IOverlaySwapChain::vt[27]/vt[28] (AdapterLuid + VidPnSourceId)
		// directly against DisplayConfig identity in monitors.dat / shared config V2 — 1-to-1 even on identical twins,
		// authoritative (trusted by FALD & standing MHC with zero beacon flash).
		// Priority 2 (legacy fallback): monitors.dat by back-buffer size -> bpc -> pins -> first-present order + beacon.
		{
			g_presentSerial++;
			bool resolvedByIdentity = false;
			if (scId && scId->valid && numMonSnap > 0) {
				int idMatch = -1;
				int idMatchCount = 0;
				for (int m = 0; m < numMonSnap; m++) {
					if (!monSnap[m].identityValid) continue;
					if (monSnap[m].adapterLuidLow == scId->adapterLuidLow &&
					    monSnap[m].adapterLuidHigh == scId->adapterLuidHigh &&
					    monSnap[m].vidPnSourceId == scId->vidPnSourceId) {
						if (idMatchCount == 0 || (scId->targetValid && monSnap[m].vidPnTargetId == scId->vidPnTargetId))
							idMatch = m;
						idMatchCount++;
					}
				}
				if (idMatchCount > 1 && scId->targetValid) {
					int exactTgt = -1, exactCount = 0;
					for (int m = 0; m < numMonSnap; m++) {
						if (monSnap[m].identityValid &&
						    monSnap[m].adapterLuidLow == scId->adapterLuidLow &&
						    monSnap[m].adapterLuidHigh == scId->adapterLuidHigh &&
						    monSnap[m].vidPnSourceId == scId->vidPnSourceId &&
						    monSnap[m].vidPnTargetId == scId->vidPnTargetId) {
							exactTgt = m;
							exactCount++;
						}
					}
					if (exactCount == 1) { idMatch = exactTgt; idMatchCount = 1; }
				}
				if (idMatchCount == 1 && idMatch >= 0) {
					const MonitorHdrState& ms = monSnap[idMatch];
					// Sanity cross-check against back-buffer dimensions so a future shifted vtable returning a
					// bogus VidPnSourceId cannot misroute across differently sized displays.
					const bool dimsAgree = (ms.width == 0 || ms.height == 0 ||
					                        (ms.width == guardDesc.Width && ms.height == guardDesc.Height));
					if (dimsAgree) {
						int ci = FindCacheIndex(cOverlayContext);
						const bool changed = (ci < 0 ||
						                      g_contextPosCache[ci].left != ms.left ||
						                      g_contextPosCache[ci].top != ms.top ||
						                      g_contextPosCache[ci].method != CTXPOS_IDENTITY);
						if (changed) {
							// Demote any stale context still claiming this position to provisional.
							for (int j = 0; j < g_numContextPosCache; j++) {
								ContextPositionCache& h = g_contextPosCache[j];
								if (h.context != cOverlayContext && !h.provisional && h.left == ms.left && h.top == ms.top) {
									AcquireSRWLockExclusive(&g_contextPosCacheLock);
									h.provisional = true;
									h.method = CTXPOS_PROVISIONAL;
									h.placedTick = GetTickCount64();
									ReleaseSRWLockExclusive(&g_contextPosCacheLock);
									g_anyProvisional = true;
								}
							}
							CacheContextPositionEx(cOverlayContext, ms.left, ms.top, CTXPOS_IDENTITY);
							int ni = FindCacheIndex(cOverlayContext);
							if (ni >= 0) {
								AcquireSRWLockExclusive(&g_contextPosCacheLock);
								g_contextPosCache[ni].provisional = false;
								ReleaseSRWLockExclusive(&g_contextPosCacheLock);
							}
							char msg[256];
							snprintf(msg, sizeof(msg),
								"25H2: Cached ctx %p pos (%d,%d) deterministic VidPn identity (LUID=%08X:%08X src=%u tgt=%u)",
								cOverlayContext, ms.left, ms.top,
								(unsigned)scId->adapterLuidHigh, scId->adapterLuidLow,
								scId->vidPnSourceId, scId->targetValid ? scId->vidPnTargetId : ms.vidPnTargetId);
							log_to_file(msg);
							RequestAsyncRoutingSave(true, monSnap, numMonSnap);
						} else {
							g_contextPosCache[ci].lastPresentSerial = g_presentSerial;
						}
						resolvedByIdentity = true;
					}
				}
			}

			int ci = FindCacheIndex(cOverlayContext);
			if (resolvedByIdentity) {
				// Already authoritatively resolved above.
			} else if (ci >= 0) {
				g_contextPosCache[ci].lastPresentSerial = g_presentSerial;
			} else {
				D3D11_TEXTURE2D_DESC bbDesc;
				backBuffer->GetDesc(&bbDesc);
				bool isFP16 = (bbDesc.Format == DXGI_FORMAT_R16G16B16A16_FLOAT);

				int matchIndices[8];
				int numMatches = 0;
				for (int m = 0; m < numMonSnap && numMatches < 8; m++) {
					if (monSnap[m].width == bbDesc.Width &&
					    monSnap[m].height == bbDesc.Height) {
						matchIndices[numMatches++] = m;
					}
				}

				if (numMatches == 1) {
					auto& ms = monSnap[matchIndices[0]];
					CacheContextPositionEx(cOverlayContext, ms.left, ms.top, CTXPOS_UNIQUE);
					char msg[256];
					snprintf(msg, sizeof(msg), "25H2: Cached ctx %p pos (%d,%d) unique match (%ux%u fmt=%d)",
						cOverlayContext, ms.left, ms.top, bbDesc.Width, bbDesc.Height, (int)bbDesc.Format);
					log_to_file(msg);
				} else if (numMatches > 1) {
					int bestIdx = -1;

					bool bpcVaries = false;
					for (int i = 1; i < numMatches; i++) {
						if (monSnap[matchIndices[i]].bpc != monSnap[matchIndices[0]].bpc) {
							bpcVaries = true; break;
						}
					}

					if (bpcVaries) {
						unsigned int targetBpc = monSnap[matchIndices[0]].bpc;
						for (int i = 1; i < numMatches; i++) {
							unsigned int b = monSnap[matchIndices[i]].bpc;
							if (isFP16 ? (b > targetBpc) : (b < targetBpc)) targetBpc = b;
						}
						int filtered[8];
						int nFiltered = 0;
						for (int i = 0; i < numMatches; i++) {
							if (monSnap[matchIndices[i]].bpc == targetBpc) {
								filtered[nFiltered++] = matchIndices[i];
							}
						}
						if (nFiltered == 1) {
							for (int i = 0; i < numMatches; i++) {
								if (matchIndices[i] == filtered[0]) { bestIdx = i; break; }
							}
						} else if (nFiltered > 1) {
							for (int i = 0; i < nFiltered; i++) matchIndices[i] = filtered[i];
							numMatches = nFiltered;
							bpcVaries = false;
						}
					}

					int method = bpcVaries ? CTXPOS_BPC : CTXPOS_ORDER;
					if (!bpcVaries) {
						if (g_routingPinsValid) {
							for (int p = 0; p < g_numRoutingPins; p++) {
								if (g_routingPins[p].context != cOverlayContext) continue;
								for (int i = 0; i < numMatches; i++) {
									auto& pm = monSnap[matchIndices[i]];
									if (pm.left != g_routingPins[p].left || pm.top != g_routingPins[p].top) continue;
									int holder = SettledHolderAt(pm.left, pm.top, cOverlayContext);
									if (holder >= 0 && g_contextPosCache[holder].method == CTXPOS_ORDER) {
										char cmsg[256];
										snprintf(cmsg, sizeof(cmsg), "routing: pin for ctx %p at (%d,%d) displaces order-matched ctx %p (now provisional)",
											cOverlayContext, pm.left, pm.top, g_contextPosCache[holder].context);
										log_to_file(cmsg);
										AcquireSRWLockExclusive(&g_contextPosCacheLock);
										g_contextPosCache[holder].provisional = true;
										g_contextPosCache[holder].method = CTXPOS_PROVISIONAL;
										g_contextPosCache[holder].placedTick = GetTickCount64();
										ReleaseSRWLockExclusive(&g_contextPosCacheLock);
										g_anyProvisional = true;
										holder = -1;
									}
									if (holder >= 0) {
										char cmsg[256];
										snprintf(cmsg, sizeof(cmsg), "routing: pin for ctx %p at (%d,%d) conflicts with live ctx %p - ignored",
											cOverlayContext, pm.left, pm.top, g_contextPosCache[holder].context);
										log_to_file(cmsg);
									} else {
										bestIdx = i;
										method = CTXPOS_PINNED;
									}
									break;
								}
								break;
							}
						}
						if (bestIdx < 0) {
							for (int pass = 0; pass < 2 && bestIdx < 0; pass++) {
								for (int i = 0; i < numMatches; i++) {
									auto& om = monSnap[matchIndices[i]];
									bool alreadyUsed = false;
									for (int c = 0; c < g_numContextPosCache; c++) {
										if (g_contextPosCache[c].left == om.left && g_contextPosCache[c].top == om.top) {
											alreadyUsed = true; break;
										}
									}
									if (!alreadyUsed && pass == 0 && g_routingPinsValid) {
										for (int p = 0; p < g_numRoutingPins; p++) {
											if (g_routingPins[p].context != cOverlayContext &&
											    g_routingPins[p].left == om.left && g_routingPins[p].top == om.top) {
												alreadyUsed = true; break;
											}
										}
									}
									if (!alreadyUsed) { bestIdx = i; break; }
								}
							}
							if (bestIdx >= 0) {
								g_routingRolled = true;
								g_routingConfirmed = false;
							} else {
								unsigned long long bestLast = ULLONG_MAX;
								for (int pass = 0; pass < 2 && bestIdx < 0; pass++) {
									for (int i = 0; i < numMatches; i++) {
										auto& om = monSnap[matchIndices[i]];
										if (pass == 0 && ProvisionalAt(om.left, om.top, cOverlayContext)) continue;
										unsigned long long last = NewestSettledPresentAt(om.left, om.top, cOverlayContext);
										if (last < bestLast) { bestLast = last; bestIdx = i; }
									}
								}
								method = CTXPOS_PROVISIONAL;
							}
						}
					}

					auto& ms = monSnap[matchIndices[bestIdx]];
					CacheContextPositionEx(cOverlayContext, ms.left, ms.top, method);
					int ni = FindCacheIndex(cOverlayContext);
					if (ni >= 0) {
						AcquireSRWLockExclusive(&g_contextPosCacheLock);
						g_contextPosCache[ni].candW = bbDesc.Width;
						g_contextPosCache[ni].candH = bbDesc.Height;
						g_contextPosCache[ni].candBpc = ms.bpc;
						g_contextPosCache[ni].provisional = (method == CTXPOS_PROVISIONAL);
						ReleaseSRWLockExclusive(&g_contextPosCacheLock);
						if (method == CTXPOS_PROVISIONAL) g_anyProvisional = true;
					}
					char msg[256];
					snprintf(msg, sizeof(msg), "25H2: Cached ctx %p pos (%d,%d) %s (bpc=%u, fp16=%d, %d candidates)",
						cOverlayContext, ms.left, ms.top,
						method == CTXPOS_BPC ? "bpc-match" : (method == CTXPOS_PINNED ? "pinned" :
						(method == CTXPOS_PROVISIONAL ? "PROVISIONAL (replacement guess)" : "order-match")),
						ms.bpc, isFP16 ? 1 : 0, numMatches);
					log_to_file(msg);
				} else {
					CacheContextPositionEx(cOverlayContext, INT_MIN, INT_MIN, CTXPOS_UNKNOWN);
					char msg[128];
					snprintf(msg, sizeof(msg), "25H2: No output match for ctx %p (%ux%u fmt=%d)",
						cOverlayContext, bbDesc.Width, bbDesc.Height, (int)bbDesc.Format);
					log_to_file(msg);
				}
				if (numMatches >= 1) RequestAsyncRoutingSave(true, monSnap, numMonSnap);
			}
			if (beaconActiveSnap) ProbeBeacon(cOverlayContext, backBuffer, monSnap, numMonSnap, beaconSnap, numBeaconSnap, beaconGenSnap, beaconSizeSnap);
			if (g_anyProvisional) ResolveProvisionalContexts(monSnap, numMonSnap);
		}

		return RenderLUT(cOverlayContext, backBuffer, rects, numRects);
	}
	catch (std::exception& ex)
	{
		MarkContextCopiesStale(cOverlayContext);   // the rects may not have reached the clean copies
		std::stringstream ex_message;
		ex_message << "Exception caught at line " << __LINE__ << ": " << ex.what() << std::endl;
		log_to_file(ex_message.str().c_str());
		return false;
	}
	catch (...)
	{
		MarkContextCopiesStale(cOverlayContext);   // the rects may not have reached the clean copies
		std::stringstream ex_message;
		ex_message << "Exception caught at line " << __LINE__ << std::endl;
		log_to_file(ex_message.str().c_str());
		return false;
	}
}

static inline bool PtrInDwmcore(const void* p)
{
	if (!p) return false;
	if (g_dwmcoreBase == 0 || g_dwmcoreEnd <= g_dwmcoreBase) return true;  // test harness / unset
	const uintptr_t a = (uintptr_t)p;
	return a >= g_dwmcoreBase && a < g_dwmcoreEnd;
}

static inline bool PtrCanonicalUser(const void* p)
{
	const uintptr_t a = (uintptr_t)p;
	return a >= 0x10000u && a < 0x00007FFFFFFFFFFFull;
}

// 25H2 hardware-protected swap chain check via IOverlaySwapChain::vt[7]() (COverlaySwapChain::IsHardwareProtected,
// PDB-verified RVA 0x1E6EC0 on dwmcore.dll 10.0.26100.9168: `8A 41 64 C3` = `mov al, [rcx+0x64]; ret`).
// SEH-guarded and shape-checked so a shifted vtable slot on a future Windows update is never blindly called.
// RenderLUT / ApplyLUTDirect also enforce D3D11_RESOURCE_MISC_HW_PROTECTED | RESTRICTED_CONTENT.
bool IsHardwareProtected_25H2(void* overlaySwapChain)
{
	__try
	{
		if (!overlaySwapChain) return false;
		void** vt = *(void***)overlaySwapChain;
		if (!PtrInDwmcore(vt)) return false;
		const unsigned char* fn = (const unsigned char*)vt[7];
		if (!PtrInDwmcore(fn)) return false;
		const bool shapeMovAl = (fn[0] == 0x8A && fn[1] == 0x41 && fn[3] == 0xC3);
		const bool shapeMovzx = (fn[0] == 0x0F && fn[1] == 0xB6 && fn[2] == 0x41 && fn[4] == 0xC3);
		if (!shapeMovAl && !shapeMovzx) {
			LOG_ONLY_ONCE("25H2: IOverlaySwapChain::vt[7] instruction shape mismatch — falling back to MiscFlags guard")
			return false;
		}
		typedef bool (__fastcall *ProtFunc)(void*);
		return ((ProtFunc)fn)(overlaySwapChain);
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		LOG_ONLY_ONCE("25H2: SEH exception in IsHardwareProtected_25H2 — falling back to MiscFlags guard")
		return false;
	}
}

// 25H2 deterministic VidPn monitor identity via IOverlaySwapChain base-class vtable slots:
//   vt[27]: GetDisplayAdapterLuid(LUID* out) — PDB-verified RVA 0x1F2EF0 on dwmcore.dll 10.0.26100.9168
//           (`48 8B 41 34  48 89 02  48 8B C2  C3` = mov rax,[rcx+disp8]; mov [rdx],rax; mov rax,rdx; ret)
//   vt[28]: GetVidPnSourceId()               — PDB-verified RVA 0x20EE60 (`8B 41 30 C3` = mov eax,[rcx+disp8]; ret)
//   vt[29]: GetVidPnTargetId()               — optional leaf on CDDisplaySwapChain (RVA 0x2BE6E0 `8B 41 3C C3`);
//           CLegacySwapChain::vt[29] is non-leaf (queries DXGI) and skipped by the leaf shape check.
// Shape-checked + SEH-guarded: any Windows update that shifts these slots safely returns false and falls back.
bool ReadSwapChainIdentity_25H2(void* overlaySwapChain, MonitorVidPnIdentity& out)
{
	out.adapterLuidLow = 0;
	out.adapterLuidHigh = 0;
	out.vidPnSourceId = 0;
	out.vidPnTargetId = 0;
	out.valid = false;
	out.targetValid = false;
	__try
	{
		if (!overlaySwapChain) return false;
		void** vt = *(void***)overlaySwapChain;
		if (!PtrInDwmcore(vt)) return false;

		const unsigned char* fn27 = (const unsigned char*)vt[27];
		const unsigned char* fn28 = (const unsigned char*)vt[28];
		if (!PtrInDwmcore(fn27) || !PtrInDwmcore(fn28)) return false;

		const bool ok27 = (fn27[0] == 0x48 && fn27[1] == 0x8B && fn27[2] == 0x41 &&
		                   fn27[4] == 0x48 && fn27[5] == 0x89 && fn27[6] == 0x02 &&
		                   fn27[7] == 0x48 && fn27[8] == 0x8B && fn27[9] == 0xC2 && fn27[10] == 0xC3);
		const bool ok28 = (fn28[0] == 0x8B && fn28[1] == 0x41 && fn28[3] == 0xC3);
		if (!ok27 || !ok28) {
			LOG_ONLY_ONCE("25H2: IOverlaySwapChain vt[27]/vt[28] shape mismatch — falling back to legacy routing")
			return false;
		}

		typedef LUID* (__fastcall *GetLuidFn)(void*, LUID*);
		typedef uint32_t (__fastcall *GetU32Fn)(void*);
		LUID luid = {};
		((GetLuidFn)fn27)(overlaySwapChain, &luid);
		const uint32_t srcId = ((GetU32Fn)fn28)(overlaySwapChain);
		if (luid.LowPart == 0 && luid.HighPart == 0) return false;

		out.adapterLuidLow = (uint32_t)luid.LowPart;
		out.adapterLuidHigh = (int32_t)luid.HighPart;
		out.vidPnSourceId = srcId;
		out.valid = true;

		const unsigned char* fn29 = (const unsigned char*)vt[29];
		if (PtrInDwmcore(fn29) && fn29[0] == 0x8B && fn29[1] == 0x41 && fn29[3] == 0xC3) {
			out.vidPnTargetId = ((GetU32Fn)fn29)(overlaySwapChain);
			out.targetValid = true;
		}
		return true;
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		out.valid = false;
		out.targetValid = false;
		LOG_ONLY_ONCE("25H2: SEH exception in ReadSwapChainIdentity_25H2 — falling back to legacy routing")
		return false;
	}
}

ID3D11Texture2D* GetBackBuffer_25H2(void* overlaySwapChain)
{
	__try
	{
		if (!overlaySwapChain) return NULL;

		void** vt = *(void***)overlaySwapChain;
		if (!PtrInDwmcore(vt)) {
			LOG_ONLY_ONCE("25H2: GetBackBuffer_25H2 rejected overlaySwapChain vtable outside dwmcore.dll")
			return NULL;
		}

		typedef void* (__fastcall *VirtFunc)(void*);

		VirtFunc func1 = (VirtFunc)vt[24];
		if (!PtrInDwmcore((const void*)func1)) {
			LOG_ONLY_ONCE("25H2: GetBackBuffer_25H2 rejected vt[24] outside dwmcore.dll")
			return NULL;
		}

		void* r1 = func1(overlaySwapChain);
		if (!PtrCanonicalUser(r1)) return NULL;

		// r1 (IBitmapResource / IDeviceTextureTarget) may live in dwmcore.dll or a companion module (dcomp/d3d):
		// check canonical user-mode pointers under SEH rather than restricting vt2/func2 to dwmcore.dll alone.
		void** vt2 = *(void***)r1;
		if (!PtrCanonicalUser(vt2)) {
			LOG_ONLY_ONCE("25H2: GetBackBuffer_25H2 rejected non-canonical vt2")
			return NULL;
		}

		VirtFunc func2 = (VirtFunc)vt2[19];
		if (!PtrCanonicalUser((const void*)func2)) {
			LOG_ONLY_ONCE("25H2: GetBackBuffer_25H2 rejected non-canonical vt2[19]")
			return NULL;
		}

		void* r2 = func2(r1);
		if (!PtrCanonicalUser(r2)) return NULL;

		ID3D11Texture2D* tex = NULL;
		HRESULT hr = ((IUnknown*)r2)->QueryInterface(IID_ID3D11Texture2D, (void**)&tex);
		if (FAILED(hr) || !tex) return NULL;

		LOG_ONLY_ONCE("25H2: Got texture via overlaySwapChain->vt[24]()->vt2[19]()->QI")
		return tex;
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		LOG_ONLY_ONCE("25H2: SEH exception in GetBackBuffer_25H2")
		return NULL;
	}
}

// ---------------------------------------------------------------------------
// CP3 S1: flip diagnostics of a 25H2 overlay context (hook_render.h OverlayCtxFlipState).
// The offsets below were read off ONE build, dwmcore.dll 10.0.26100.9168; on any other build nothing is read (the
// loaded module's own RSDS identity must match, not a file or a version string). Values only: never written, never
// used for a decision. Logged change-gated and rate-limited (NoteOverlayCtxFlipState), never per present.
// ---------------------------------------------------------------------------
static const uint8_t  kFlipDiag9168Guid[16] = { 0x35, 0x86, 0x5D, 0x24, 0x56, 0x52, 0x69, 0x8E,
                                                0xCD, 0x9C, 0x8C, 0x4F, 0xD2, 0x3F, 0x23, 0xD8 };   // 245D8635-5256-8E69-CD9C-8C4FD23F23D8
static const uint32_t kFlipDiag9168Age         = 1u;
static const uint32_t kFlipDiag9168SizeOfImage = 0x42F000u;
// The two output swap chain classes' vtables on that build (src/dwm_symbol_resolver.cpp kKnownBuilds, PDB-verified).
static const uint32_t kFlipDiag9168DDisplayVtRva = 0x3097C0u;   // CDDisplaySwapChain::`vftable'
static const uint32_t kFlipDiag9168LegacyVtRva   = 0x30A810u;   // CLegacySwapChain::`vftable'
// COverlayContext fields (offsets from the context's `this`).
static const size_t kCtxPlaneCaps      = 0x28;
static const size_t kCtxDirectFlipInfo = 0x4C28;   // pointer
static const size_t kCtxWddmVersion    = 0x4C30;
static const size_t kCtxConversionFlag = 0x4C69;
static const size_t kCtxNativeIFlipCap = 0x4C75;
// DirectFlipInfo fields.
static const size_t kDfiState = 0x30;
static const size_t kDfiKind  = 0x34;
static const size_t kDfiIFlip = 0x6A;

static std::atomic<const int*> s_flipDiagOtm{ NULL };
static std::atomic<const int*> s_flipDiagDif{ NULL };

void SetOverlayCtxFlipDiagGlobals(const int* overlayTestMode, const int* disableIndependentFlip)
{
	s_flipDiagOtm.store(overlayTestMode, std::memory_order_release);
	s_flipDiagDif.store(disableIndependentFlip, std::memory_order_release);
}

static bool FlipDiagBuildIsAudited(const DwmHookResolution* res)
{
	if (!res || !res->hasGuid) return false;
	if (res->pdbAge != kFlipDiag9168Age || res->sizeOfImage != kFlipDiag9168SizeOfImage) return false;
	if (memcmp(res->pdbGuid, kFlipDiag9168Guid, sizeof(kFlipDiag9168Guid)) != 0) return false;
	if (g_dwmcoreBase == 0 || g_dwmcoreEnd <= g_dwmcoreBase) return false;
	return (g_dwmcoreEnd - g_dwmcoreBase) >= (uintptr_t)kFlipDiag9168SizeOfImage;
}

bool OverlayCtxFlipDiagSupported(const DwmHookResolution* res)
{
	return FlipDiagBuildIsAudited(res);
}

// One SEH-guarded int read (the registry-backed DWM globals).
static bool FlipDiagReadInt(const int* p, int32_t* out)
{
	if (!p) return false;
	__try
	{
		*out = *(const volatile int*)p;
		return true;
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		return false;
	}
}

bool ReadOverlayCtxFlipState_25H2(const void* ctx, const void* osc, const DwmHookResolution* res, OverlayCtxFlipState* out)
{
	if (!out) return false;
	memset(out, 0, sizeof(*out));
	if (!ctx || !PtrCanonicalUser(ctx) || !FlipDiagBuildIsAudited(res)) return false;

	const unsigned char* c = (const unsigned char*)ctx;
	const void* dfi = NULL;
	__try
	{
		out->planeCaps      = *(const volatile uint32_t*)(c + kCtxPlaneCaps);
		out->wddmVersion    = *(const volatile uint32_t*)(c + kCtxWddmVersion);
		out->conversionFlag = *(const volatile uint8_t*)(c + kCtxConversionFlag);
		out->nativeIFlipCap = *(const volatile uint8_t*)(c + kCtxNativeIFlipCap);
		dfi = *(const void* const volatile*)(c + kCtxDirectFlipInfo);
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		memset(out, 0, sizeof(*out));
		LOG_ONLY_ONCE("FLIP diag: SEH exception reading the overlay context - the diagnostics stay silent for it")
		return false;
	}

	out->directFlipInfo = dfi;
	if (dfi && PtrCanonicalUser(dfi)) {
		const unsigned char* d = (const unsigned char*)dfi;
		__try
		{
			out->dfState = *(const volatile uint32_t*)(d + kDfiState);
			out->dfKind  = *(const volatile uint32_t*)(d + kDfiKind);
			out->dfIFlip = *(const volatile uint8_t*)(d + kDfiIFlip);
			out->dfInfoValid = 1;
		}
		__except (EXCEPTION_EXECUTE_HANDLER)
		{
			out->dfState = 0;
			out->dfKind = 0;
			out->dfIFlip = 0;
			out->dfInfoValid = 0;
		}
	}

	out->oscClass = OSC_CLASS_NONE;
	if (osc && PtrCanonicalUser(osc)) {
		const void* vt = NULL;
		__try
		{
			vt = *(const void* const volatile*)osc;
		}
		__except (EXCEPTION_EXECUTE_HANDLER)
		{
			vt = NULL;
		}
		out->oscVtable = vt;
		if (vt) {
			const uintptr_t a = (uintptr_t)vt;
			if (a == g_dwmcoreBase + kFlipDiag9168DDisplayVtRva)    out->oscClass = OSC_CLASS_DDISPLAY;
			else if (a == g_dwmcoreBase + kFlipDiag9168LegacyVtRva) out->oscClass = OSC_CLASS_LEGACY;
			else                                                    out->oscClass = OSC_CLASS_OTHER;
		}
	}

	out->otmValid = FlipDiagReadInt(s_flipDiagOtm.load(std::memory_order_acquire), &out->overlayTestMode) ? 1 : 0;
	out->difValid = FlipDiagReadInt(s_flipDiagDif.load(std::memory_order_acquire), &out->disableIFlip) ? 1 : 0;
	return true;
}

// The RTTI name of a vtable inside dwmcore.dll (x64 complete object locator at vtable[-1]: signature 1, its own RVA as
// pSelf, the type descriptor's name at +16), or "" when the build carries none. SEH helper without C++ objects; called
// only when a context's swap chain vtable changed.
static bool FlipDiagReadRttiName(const void* vtable, char* out, size_t cap)
{
	if (!out || cap < 2) return false;
	out[0] = '\0';
	if (!vtable || g_dwmcoreBase == 0 || g_dwmcoreEnd <= g_dwmcoreBase) return false;
	const uintptr_t vt = (uintptr_t)vtable;
	if (vt < g_dwmcoreBase + sizeof(void*) || vt >= g_dwmcoreEnd) return false;
	const size_t imgSize = (size_t)(g_dwmcoreEnd - g_dwmcoreBase);
	size_t n = 0;
	bool ok = false;
	__try
	{
		const uintptr_t col = *(const uintptr_t*)(vt - sizeof(void*));
		if (col >= g_dwmcoreBase && col + 24u <= g_dwmcoreEnd) {
			const uint32_t* w = (const uint32_t*)col;
			const uint32_t tdRva = w[3];
			const uint32_t selfRva = w[5];
			if (w[0] == 1u && (uintptr_t)selfRva == col - g_dwmcoreBase &&
			    tdRva != 0u && (size_t)tdRva + 16u < imgSize) {
				const char* name = (const char*)(g_dwmcoreBase + tdRva + 16u);
				ok = true;
				while (n + 1 < cap && (size_t)tdRva + 16u + n < imgSize) {
					const char ch = name[n];
					if (ch == '\0') break;
					if (ch < 0x20 || ch > 0x7E) { ok = false; break; }
					out[n++] = ch;
				}
			}
		}
	}
	__except (EXCEPTION_EXECUTE_HANDLER)
	{
		ok = false;
	}
	if (!ok || n == 0) { out[0] = '\0'; return false; }
	out[n] = '\0';
	return true;
}

static const char* FlipDiagOscClassName(uint8_t c)
{
	switch (c) {
	case OSC_CLASS_DDISPLAY:   return "DD";
	case OSC_CLASS_LEGACY:     return "Legacy";
	case OSC_CLASS_CONVERSION: return "Conversion";
	case OSC_CLASS_OTHER:      return "other";
	default:                   return "none";
	}
}

// Every field but the raw DirectFlipInfo pointer (its presence is compared) and the class (follows the vtable).
static bool FlipDiagSame(const OverlayCtxFlipState& a, const OverlayCtxFlipState& b)
{
	return a.planeCaps == b.planeCaps && a.wddmVersion == b.wddmVersion &&
	       a.conversionFlag == b.conversionFlag && a.nativeIFlipCap == b.nativeIFlipCap &&
	       a.oscVtable == b.oscVtable && a.dfInfoValid == b.dfInfoValid &&
	       a.dfState == b.dfState && a.dfKind == b.dfKind && a.dfIFlip == b.dfIFlip &&
	       a.otmValid == b.otmValid && a.difValid == b.difValid &&
	       (!a.otmValid || a.overlayTestMode == b.overlayTestMode) &&
	       (!a.difValid || a.disableIFlip == b.disableIFlip);
}

struct FlipDiagEntry {
	const void* ctx;
	OverlayCtxFlipState st;          // the last state seen (oscClass refined from the RTTI name)
	char rtti[64];                   // the swap chain vtable's RTTI name ("" = none)
	unsigned long long lastUse;      // LRU clock
	unsigned long long lastLogTick;  // GetTickCount64 of the last line (0 = never)
	uint32_t lines;                  // lines written for this context
	uint32_t suppressed;             // changes since the last line that got no line of their own
	bool pendingLog;                 // the state changed inside the rate limit: log it once the gap has passed
};
static SRWLOCK s_flipDiagLock = SRWLOCK_INIT;
static FlipDiagEntry s_flipDiag[16] = {};
static int s_numFlipDiag = 0;
static unsigned long long s_flipDiagClock = 0;
static const uint32_t kFlipDiagFastLines = 32u;          // the first lines of a context: at most one per 250 ms
static const unsigned long long kFlipDiagFastGapMs = 250ull;
static const unsigned long long kFlipDiagSlowGapMs = 30000ull;   // afterwards: one per 30 s (a flapping field)

void NoteOverlayCtxFlipState(const void* ctx, const OverlayCtxFlipState& st)
{
	if (!ctx) return;
	char msg[400];
	msg[0] = '\0';
	if (!TryAcquireSRWLockExclusive(&s_flipDiagLock)) return;   // diagnostics never wait
	int idx = -1;
	for (int i = 0; i < s_numFlipDiag; i++)
		if (s_flipDiag[i].ctx == ctx) { idx = i; break; }
	bool isNew = false;
	if (idx < 0) {
		if (s_numFlipDiag < (int)_countof(s_flipDiag)) {
			idx = s_numFlipDiag++;
		} else {
			idx = 0;
			for (int i = 1; i < s_numFlipDiag; i++)
				if (s_flipDiag[i].lastUse < s_flipDiag[idx].lastUse) idx = i;
		}
		memset(&s_flipDiag[idx], 0, sizeof(s_flipDiag[idx]));
		s_flipDiag[idx].ctx = ctx;
		isNew = true;
	}
	FlipDiagEntry& e = s_flipDiag[idx];
	e.lastUse = ++s_flipDiagClock;
	const bool changed = isNew || !FlipDiagSame(e.st, st);
	if (!changed && !e.pendingLog) {
		ReleaseSRWLockExclusive(&s_flipDiagLock);
		return;
	}
	if (changed) {
		if (isNew || e.st.oscVtable != st.oscVtable)
			FlipDiagReadRttiName(st.oscVtable, e.rtti, sizeof(e.rtti));
		uint8_t cls = st.oscClass;
		if (cls == OSC_CLASS_OTHER && strstr(e.rtti, "Conversion") != NULL) cls = OSC_CLASS_CONVERSION;
		e.st = st;
		e.st.oscClass = cls;
	}
	const unsigned long long now = GetTickCount64();
	const unsigned long long gap = e.lines < kFlipDiagFastLines ? kFlipDiagFastGapMs : kFlipDiagSlowGapMs;
	if (!isNew && e.lastLogTick != 0 && now - e.lastLogTick < gap) {
		if (changed) { e.suppressed++; e.pendingLog = true; }
		ReleaseSRWLockExclusive(&s_flipDiagLock);
		return;
	}
	const OverlayCtxFlipState& s = e.st;
	char otm[16], dif[16], sup[48];
	if (s.otmValid) snprintf(otm, sizeof(otm), "%d", (int)s.overlayTestMode); else snprintf(otm, sizeof(otm), "n/a");
	if (s.difValid) snprintf(dif, sizeof(dif), "%d", (int)s.disableIFlip); else snprintf(dif, sizeof(dif), "n/a");
	if (e.suppressed) snprintf(sup, sizeof(sup), " (+%u changes suppressed)", e.suppressed); else sup[0] = '\0';
	snprintf(msg, sizeof(msg),
		"FLIP ctx %p%s: osc=%s %s vt=%p | planes=0x%X wddm=0x%X conv=%u ifcap=%u | dfi=%s %p state=%u kind=%u iflip=%u"
		" | otm=%s dif=%s%s",
		ctx, isNew ? " (new)" : "", FlipDiagOscClassName(s.oscClass), e.rtti[0] ? e.rtti : "-", s.oscVtable,
		s.planeCaps, s.wddmVersion, (unsigned)s.conversionFlag, (unsigned)s.nativeIFlipCap,
		s.dfInfoValid ? "yes" : "no", s.directFlipInfo, s.dfState, s.dfKind, (unsigned)s.dfIFlip,
		otm, dif, sup);
	e.lastLogTick = now ? now : 1ull;
	e.lines++;
	e.suppressed = 0;
	e.pendingLog = false;
	ReleaseSRWLockExclusive(&s_flipDiagLock);
	log_to_file(msg);   // outside the lock: file I/O, on a change only
}
