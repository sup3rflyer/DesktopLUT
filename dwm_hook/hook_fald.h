// DesktopLUT DWM Hook - hook_fald.h
// The FALD (mini-LED local dimming) context-dependence correction, running inside dwm.exe.
//
// The STATELESS layer — stat -> boost -> conv -> gain, twice (two inverse rounds), then the pixel
// pass — plus the stateless starfield feature: starfield balancing (S0-S2, before round 0), a
// pure function of the current frame. And LED lag — the temporal drive state (pass 1b modes 1/2 with its delay ring,
// pass 1c the panel clock, the settle hold) — whose bookkeeping is shared/fald_temporal.cpp, the SAME code the overlay
// runs. Its one hook-specific part: DWM presents nothing on a static desktop, so while the state settles the DLL
// signals DWM_HOOK_FALD_SETTLE_EVENT and the host keeps DWM composing (src/dwm_inject.cpp FaldSettleKickThread).
// src/fald.h documents each of those as bit-identical when off, so leaving them out is not a
// behaviour fork: with them off, this path must produce EXACTLY what the overlay path produces for
// the same input frame. That is the acceptance gate, and it is why there is no "hook variant" of
// any formula here — the HLSL in shared/fald_shader.h and the file reader in shared/fald_panel.h
// are the same code both paths run.
//
// Everything here runs on DWM's own device and immediate context, inside the Present path. Two
// consequences shape the code. A failure must degrade to an uncorrected frame rather than take DWM
// down, and unlike the rest of the hook this file does NOT throw: by the time the passes run, the
// LUT pass has already gone to the intermediate instead of the back buffer, so an exception would
// leave the back buffer unwritten — every fallible step is checked and reported by return value
// instead. And every binding made here must be cleared before returning (FaldUnbindAll): DWM reuses
// this context for its own rendering, where a stale SRV is a wrong texture and a stale UAV a GPU
// fault.
#pragma once

#include <dxgiformat.h>

#include "dwm_hook_config.h"
#include "fald_panel.h"

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11ShaderResourceView;
struct ID3D11RenderTargetView;
struct ID3D11Texture2D;
struct ID3D11Buffer;

// The binding ranges the layer touches on DWM's immediate context, as the HLSL declares them
// (t0..t39, u0..u7). hook_render.cpp clears these same ranges in its own cleanup paths — a slot
// this layer left bound is DWM's problem the moment the hook returns.
#define HOOK_FALD_SRV_SLOTS 40  // t0..t39: the layer t0..t19, the fused star graph's gate t20 and its combine's partials t21 / t22
                                // (t23..t35 free), the conv pass's float4 kernel views t36 / t37, the touched-zone list (or
                                // the star list) t38, the packed fields t39
#define HOOK_FALD_UAV_SLOTS 8   // u0..u7: the statistic pass binds up to u7 (the core's node partials)

// Per-monitor GPU resources + the panel file they were built for. Owned by hook_fald.cpp, handed
// out by FaldAcquire and released wholesale by FaldReleaseAll (UninitializeStuff).
struct FaldMonitor;

// The layer's shaders, created on DWM's device from SHIPPED BYTECODE (shared/fald_bytecode.h; nothing is compiled inside
// dwm.exe) and only when a monitor needs the layer — RenderLUT asks on a present of a monitor whose layer switch is on or
// that has a live panel file announced; a hook user who never enables FALD creates nothing.
// FaldInitShadersStep does a bounded SLICE of that work per call: it creates shader objects (~0.1 ms each on an RTX 5090,
// FALD_SH_COUNT = 27 of them, then the sampler / rasterizer state) until `budgetUs` microseconds of the calling
// present are spent — at least one object per call, budgetUs < 0 = everything now — and returns true once the layer can
// run (FaldShadersReady). Until then the caller's present takes the path without the layer. A creation the layer cannot
// run without failing latches FaldShadersFailed for this attach (logged once; FaldReleaseShaders clears it).
// FaldInitShaders = everything at once (the tests; ~3.4 ms).
#define FALD_INIT_STEP_BUDGET_US 250.0
bool FaldInitShadersStep(ID3D11Device* dev, ID3D11DeviceContext* ctx, double budgetUs = FALD_INIT_STEP_BUDGET_US);
bool FaldInitShaders(ID3D11Device* dev, ID3D11DeviceContext* ctx);
void FaldReleaseShaders();
bool FaldShadersReady();
bool FaldShadersFailed();

// Read the panel parameter files the host staged for this injection ("<left>_<top>.bin" and
// "<left>_<top>_hdr.bin" under <lutFolder>\fald). Called once at attach, beside AddLUTs: the
// staging directory is deleted right after injection, so there is no second chance and no polling.
// Returns the number of files parsed. Files that fail to parse are logged and skipped.
int FaldLoadPanelFiles(const char* lutFolder);

// Live panel-file delivery (dwm_hook_config.h DwmHookFaldPanelBlob): `panelGen` = the generations the shared config
// carries for this monitor ([0] SDR, [1] HDR; DwmHookFaldTuning::panelGen), `hostPid` = its hostPid (the section name).
// Takes a generation not processed yet into the panel table — at most one per call, in a present of THAT monitor, so
// another monitor's present never pays for it. Cheap when nothing moved (two compares, no lock). Under the panel table's
// lock, only TRIED: busy (another present thread is in the table) = taken on a later present, never waited for. The
// monitor's layer then switches to the new file at its next FaldAcquire in that mode (between two presents; a file it
// cannot build goes back to the last one it built).
void FaldSyncPanelDeliveries(int left, int top, unsigned int hostPid, const unsigned int panelGen[2]);

// The monitor's resources, built on first use for this (position, mode, frame size, format).
// Returns null when there is no panel file for it, when the file's transfer does not match the
// mode, when the lattice does not fit the frame, or when a resource could not be created — all of
// which are logged once and then latched, so a bad file costs one log line, not one per frame.
// `format` is the back buffer's, which the full-size intermediate below has to match.
// A file delivered live since the entry was built is swapped in here, before any pass of the present: the panel part
// is rebuilt (LED-lag state reset), the clean source stays primed; if it cannot be built the entry keeps running on
// the previous file and the panel slot goes back to it (logged once, acknowledged to the host as BUILD_FAILED). The
// decision is shared/fald_panel_live.h FaldLayerDecide (unit-tested). Takes the panel table's lock with TRY only: busy
// = the entry runs as it is this present (a swap waits; an entry not running stays off once more).
FaldMonitor* FaldAcquire(int left, int top, bool isHdr, unsigned int width, unsigned int height,
                         DXGI_FORMAT format);
// Stepped build variant for DWM's Present path: spreads a first/resize BuildMonitor (~9 ms CPU at 4K) across bounded
// per-present slices (stepBudgetUs, default 250 us) so DWM never drops a frame when enabling FALD. Returns null while
// building (setting *outInProgress = true and waking that monitor via its settle event so a static desktop finishes in
// a few refreshes) and returns the borrowed FaldMonitor once complete. Passing stepBudgetUs == 0 behaves identically
// to synchronous FaldAcquire.
constexpr unsigned int FALD_BUILD_STEP_BUDGET_US = 250u;
FaldMonitor* FaldAcquireStepped(int left, int top, bool isHdr, unsigned int width, unsigned int height,
                                DXGI_FORMAT format, unsigned int stepBudgetUs = FALD_BUILD_STEP_BUDGET_US,
                                bool* outInProgress = nullptr);
// Wake a static desktop to run the next stepped FALD init slice on (left, top) via its settle event (or prime fallback).
void FaldRequestInitStepWake(int left, int top);
// A non-null FaldAcquire BORROWS the entry for the present: no swap, build, stale mark or release touches it until it
// is returned. Every non-null result must be returned exactly once, at the end of the present's use of it, on every
// path (RenderLUT: FaldBorrowScope). Never waits.
void FaldReturn(FaldMonitor* m);

// The layer's own full-size intermediate. The hook's LUT/tonemap pass renders the WHOLE frame here
// instead of the back buffer, and FaldRun reads it and writes the back buffer. With no such pass the
// layer reads its clean source directly (FaldRun useCleanAsSource) and the intermediate is never made:
// it is created on the first call of either accessor (null = it could not be, logged once and latched
// until the entry's frame part is rebuilt: the caller then runs no layer while a LUT pass is wanted).
// It belongs to the monitor rather than being one global: two FALD monitors of different sizes would
// otherwise recreate it on alternate frames.
ID3D11RenderTargetView* FaldIntermediateRTV(FaldMonitor* m);
ID3D11Texture2D* FaldIntermediateTexture(FaldMonitor* m);

// The layer's clean source (see FaldMonitor::cleanTex): the composed frame before any of our passes,
// kept current from DWM's dirty rects only. DWM re-composes nothing outside those rects — the back
// buffer there holds the previous frame's finished (corrected) output — so the layer must never read
// the back buffer wholesale, or it corrects its own output again every present.
// FaldUpdateClean copies this present's dirty rects in and returns true once the copy is PRIMED
// (a full-frame rect has landed since it went stale); until then the caller must not run the layer.
// FaldMarkStale is called for every present of a monitor the layer did NOT see (layer off, other
// mode): the rects of that present never reached the copy, so it has to be re-primed.
// debandMargin: how far outside a dirty rect the LUT pass of this present changes pixels (4 with the FP16 deband on,
// whose taps reach 3.5 px; 0 otherwise). The zones and the pixel pass of the change-driven path take the rects widened
// by it (clamped to the frame); the copy and its priming take the rects as they are.
bool FaldUpdateClean(FaldMonitor* m, ID3D11Texture2D* backBuffer, const struct tagRECT* rects, int numRects,
                     int debandMargin = 0);
// The change-driven path (shared/fald_change.h), decided per present AFTER FaldUpdateClean and FaldSetLiveSettings and
// BEFORE the LUT / tone map pass: true = this present's run recomputes only the zones the present's rects touched, so the
// caller draws only those rects into the intermediate (the rest of it is the previous run's frame, which the same LUT
// pass — lutPassKey equal — made of the same clean pixels); false = the full frame as always. FaldRun follows the plan
// (its pixel pass covers the rects, and the whole frame only if anything moved: the GPU decides).
bool FaldPlanPartial(FaldMonitor* m, unsigned long long lutPassKey);
void FaldMarkStale(int left, int top);
// Every entry: a present whose monitor cannot be resolved went past the layer (the conservative fallback). Only marks
// them: each entry applies the mark on its own position's next present (no thread changes another monitor's entry).
void FaldMarkAllStale();
// At least one panel file is held (staged for this injection, or delivered since): the hook has FALD work even with no
// .cube and no tonemap.
bool FaldHasAnyPanelFile();
ID3D11Texture2D* FaldCleanTexture(FaldMonitor* m);
ID3D11ShaderResourceView* FaldCleanSRV(FaldMonitor* m);
// Ask the host for one full-screen DWM recomposition (primes any dirty-rect-fed clean copy on a static desktop).
// Throttled to once a second across all callers; false = not signalled this time, ask again later.
bool HookRequestFullRecompose();

// Live settings from the shared config (DwmHookSharedConfig::faldFlags + the tuning tail), applied to
// the next run. star: starfield balancing. tuning = null: its defaults (older host). The tail's starfield fields are the
// values in effect: the host resolved AUTO from the panel file (shared/fald_starfield.h) before it packed them.
// monW / monH: the monitor's desktop size (the host's monitors[] entry; 0 = unknown = the frame's). While a debug view is
// on, the rects in tuning->exempt (DesktopLUT's own windows, monitor pixels; shared/fald_exempt.h) are mapped onto the
// frame with it and drawn again with the view off.
// coreForce: the core layer's rate-cap governor never caps the full path (faldFlags bit 11, INI [General] FaldCoreForce;
// shared/fald_core_governor.h).
// convHint: the host's cached conv variant for this display + 1 (faldFlags bits 20-23, DwmHookFaldConvHint; 0 = none):
// used instead of timing the variants (an auto-tune still running ends), unless a test seam says otherwise
// (g_faldConvTuneOverride 0 / 1). The variants' outputs are byte-identical: only the speed depends on it.
void FaldSetLiveSettings(FaldMonitor* m, unsigned int debugMode, int pedMode, bool star,
                         const DwmHookFaldTuning* tuning, unsigned int monW = 0, unsigned int monH = 0,
                         bool coreForce = false, unsigned int coreMode = 0, unsigned int convHint = 0);

// Run the correction: read the frame left in this monitor's intermediate (full frame, FP16 scRGB,
// 1.0 = 80 nits) and write the corrected frame into `dstRTV` (the back buffer). Leaves nothing
// bound on DWM's context. Does not throw: a failure inside it would leave the back buffer
// unwritten, so every step that can fail is checked and the caller is told to fall back by the
// return value (false = copy the intermediate to the back buffer and carry on uncorrected).
// newContent: this present carries a content change (not only the host's settle kick — see
// DWM_HOOK_FALD_SETTLE_EVENT); it re-arms the LED-lag settle hold.
// lutPassKey: the identity of what the LUT / tone map pass made of the clean copy this present (equal keys = the same
// pass on the same inputs; 0 = unknown or time-varying, e.g. the dynamic peak): the change-driven path needs it known.
// frameChanged / frameChangedOffset (shared/fald_change.h changeFlags[3]): a buffer whose uint at that byte offset the GPU
// set to 1 when the pass that made the intermediate changed the WHOLE frame this present — the dynamic tone map's peak
// moved (shared/peak_detect.h: the smoothing pass's draw arguments, PEAK_ARGS_MOVED_OFFSET) — and 0 when it is the same
// function as at the previous present; null = the pass is the same function whenever lutPassKey is equal. On a partial
// run the layer copies it into its change flags (GPU to GPU, no readback) and its decide passes order full sweeps when set.
// useCleanAsSource: no LUT / tone map / preview pass ran before the layer — every pass reads the clean copy itself
// (FaldCleanSRV) as its source frame, and the caller copies nothing into the intermediate (whose content would be that
// copy, byte for byte). On false the caller falls back to copying the CLEAN texture into the back buffer. The caller's
// lutPassKey must tell the two apart (hook_render.cpp: the no-pass key is used only with this flag).
// A held run (the core governor's cap) on a complete state draws only this present's rects (FaldUpdateClean's) with the
// standing fields — outside them the back buffer already holds those fields' output over the same source — when the
// lutPassKey equals the last run's and frameChanged is null; the next run that is not held re-sweeps the zones of every
// held run's rects. Otherwise a held run draws the whole frame and the next run is full.
#define FALD_RUN_HAS_FRAME_KEY 1
#define FALD_RUN_HAS_FRAME_CHANGED 1
#define FALD_RUN_HAS_CLEAN_SOURCE 1
bool FaldRun(FaldMonitor* m, ID3D11RenderTargetView* dstRTV, bool newContent, unsigned long long lutPassKey = 0,
             ID3D11Buffer* frameChanged = nullptr, unsigned int frameChangedOffset = 0, bool useCleanAsSource = false);
// Test seam (both builds; tests only): 0 = a held run always draws the whole frame (the behaviour before the held runs'
// rects), -1 = the rule above.
extern int g_faldHeldRectsOverride;

// Microseconds the last FaldRun spent on the CPU side of the present path (QPC span around the
// dispatches; the GPU work is asynchronous). Logged periodically so the frame cost is a number
// rather than a guess — the first risk on the phase-one list.
double FaldLastRunMicros(const FaldMonitor* m);

// One-shot field dump for the acceptance gate: the next run writes drive / B_true / B_est / the
// input frame / the output frame into `dir` (same file names and layouts as the overlay path's
// runtime.fald_dump, so the two are diffed directly, and both against dlc/fald/gpuemu.py).
// ONE frame only — per-frame readback in DWM's present path is the stall recorded in
// HANDOFF_HAGS_FLIPQUEUE_2026-09-06.md. Triggered by a file, not by shared memory: the dump is a
// development act, and the trigger file names the output directory.
void FaldPollDumpRequest();

// Authenticated host-triggered FALD dump: arms the next run on the display at (left, top) to write
// its fields into the DLL's own hook\fald_dump\ directory (never an arbitrary path).
void FaldArmHookDump(int left, int top);

void FaldReleaseAll();

// Why the layer does not run for (left, top, mode) — dwm_hook_config.h DwmHookFaldRefusal — published in the status
// section's core entry (DwmHookFaldCoreExtra bits 24-27, with the twin-drop count in bits 28-30) for the host's FALD
// panel and state.get. Kept per (position, mode), not per entry (most refusals have no entry: no file, a twin guess, a
// legacy SDR present). Change-gated: the section is written only when the reported pair moved (or a busy section made
// an earlier write wait), never per present otherwise; never waits (try-locks only), no I/O, no heap. The layer's own
// paths report the rest: FaldAcquire (NO_FILE, BAD_FILE, LATTICE, BUILD_FAILED; the twin-drop count when a twin
// context's present finds the entry in use), and a run that succeeds clears it (NONE).
void FaldReportRefusal(int left, int top, bool isHdr, uint32_t refusal);

#ifdef DLUT_HOOK_TESTING
// Test seams (tests/test_fald_hook.cpp; the test exe only, never the DLL): a live panel delivery without its named
// section (true = ingested: the entry swaps at its next FaldAcquire), and read access to an entry's state.
struct ID3D11Buffer;
bool FaldTestDeliver(int left, int top, bool isHdr, unsigned int gen, const void* payload, size_t bytes);
ID3D11Buffer* FaldTestCB(FaldMonitor* m);
// The entry's core governor state (shared/fald_core_governor.h FaldCoreGovState as a number) and its held runs.
unsigned int FaldTestCoreGovState(const FaldMonitor* m);
unsigned long long FaldTestHeldRuns(const FaldMonitor* m);
// The panel clock's k of the last run (shared/fald_temporal.h clkElapsed), whether that run seeded the clocks, and whether
// it took the change-driven path.
unsigned long long FaldTestClockElapsed(const FaldMonitor* m);
bool FaldTestClockSeeded(const FaldMonitor* m);
bool FaldTestLastPartial(const FaldMonitor* m);
// The layer's GPU commands of a present, by pass (tests/test_perf.cpp's per-pass timing and the "did not run" tests): a
// hook called before and after each pass the host ISSUES. slot < 0 = issued directly (it runs); slot >= 0 = an indirect
// dispatch / draw whose arguments stand at that byte offset of the arguments buffer (FaldTestArgs; shared/fald_change.h
// FALD_ARGS_*) or, for the slots FaldArgsLate names, of the late one (FaldTestLateArgs) — it ran iff those arguments are
// non-zero (a test reads the buffers back after the present: a slot's last value is the one its pass was run with).
enum FaldHookPass : unsigned int {
    FALD_HP_CLEAN_COPY = 0,   // FaldUpdateClean: this present's rects, back buffer -> the clean copy
    FALD_HP_PREDECIDE,        // the "frame changed everywhere" word's copy + the decide before any sweep
    // (the fused star graph, shared/fald_shader.h above g_faldStarFuseSource: STAR_S0 / STAR_S0_FULL = S0F, STAR_S3 = the
    // zone gate and the star list, STAT0 = round 0's sweep over that list, slot FALD_ARGS_STAT0_STAR)
    FALD_HP_STAR_S0, FALD_HP_STAR_S0_FULL, FALD_HP_DECIDE_STAR, FALD_HP_STAR_S1, FALD_HP_STAR_S2, FALD_HP_STAR_S3,
    FALD_HP_CLOCK_WATCH,      // pass 1c-0: is every zone's clock confined (shared/fald_temporal.h: the clock at rest)
    FALD_HP_CLOCK,
    FALD_HP_STAT0, FALD_HP_STAT0_FULL, FALD_HP_DECIDE0, FALD_HP_CORE_ZONE, FALD_HP_CONV0, FALD_HP_GAIN0, FALD_HP_CORE_CAP0,
    FALD_HP_STAT1, FALD_HP_STAT1_FULL, FALD_HP_DECIDE1, FALD_HP_CONV1, FALD_HP_GAIN1, FALD_HP_CORE_CAP1,
    FALD_HP_COMMIT, FALD_HP_PIXEL_FULL, FALD_HP_PIXEL_RECTS, FALD_HP_TUNE,
    FALD_HP_COUNT
};
const char* FaldHookPassName(unsigned int pass);
struct FaldHookPassHook {
    virtual void Before(ID3D11DeviceContext* ctx, unsigned int pass, int slot) = 0;
    virtual void After(ID3D11DeviceContext* ctx, unsigned int pass) = 0;
};
extern FaldHookPassHook* g_faldHookPassHook;
ID3D11Buffer* FaldTestArgs(FaldMonitor* m);
ID3D11Buffer* FaldTestLateArgs(FaldMonitor* m);
// The fused star graph's zone gate (shared/fald_shader.h FaldStarGateWords uints, Z = cols * rows): [z] = the threshold's
// bits, [Z] = "some zone acts", [Z + 1 + z] = act. Null while the starfield is off or the graph's buffers do not exist.
ID3D11Buffer* FaldTestStarGate(FaldMonitor* m);
// The run's kind of the last FaldRun: 0 full, 1 partial (the GPU decided the rest), 2 held (the governor's cap), 3 idle
// (nothing could have changed: no GPU command issued at all).
unsigned int FaldTestLastRunKind(const FaldMonitor* m);
// The conv auto-tune (shared/fald_conv_tune.h): its state (FaldConvTuner::State as a number; 2 = still tuning) and the
// sub-offsets per thread of the variant in use.
unsigned int FaldTestConvTuneState(const FaldMonitor* m);
unsigned int FaldTestConvSo(const FaldMonitor* m);
// The clock at rest (shared/fald_temporal.h): the watch pass's words (4 uints: the last clock run with a zone not
// confined, the last clock run's number, its flags, 0) and its per-zone levels (cols * rows float4) for a test's own
// readback; what the entry's non-blocking readbacks have reported so far (clock runs at rest; the newest run reported
// and whether it rested); the settle hold's refreshes still owed.
ID3D11Buffer* FaldTestClockRestWords(FaldMonitor* m);
ID3D11Buffer* FaldTestClockLevels(FaldMonitor* m);
unsigned long long FaldTestClockRestRuns(const FaldMonitor* m);
unsigned int FaldTestClockRestSeq(const FaldMonitor* m);
bool FaldTestClockRestKnown(const FaldMonitor* m);
unsigned int FaldTestClockRunSeq(const FaldMonitor* m);
unsigned int FaldTestSettleLeft(const FaldMonitor* m);
ID3D11Texture2D* FaldTestClockTex(FaldMonitor* m, unsigned int which);   // 0 / 1 the clocks' states, 2 the target, 3 B_true's map, 4 B_est's
// The fast paths' state: the rects kept from held runs that drew only their rects (0 after a run that was not held),
// whether the intermediate exists (made on demand), and whether every conv variant's tables / the tune scratch exist.
unsigned int FaldTestHeldRectCount(const FaldMonitor* m);
bool FaldTestHasIntermediate(const FaldMonitor* m);
unsigned int FaldTestConvVariantsBuilt(const FaldMonitor* m);   // bit v = variant v's tables exist
bool FaldTestHasTuneScratch(const FaldMonitor* m);
#endif
