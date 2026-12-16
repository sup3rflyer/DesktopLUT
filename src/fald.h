// FALD (mini-LED local dimming) context-dependence correction — the OVERLAY path's layer (HDR, and SDR under
// Windows ACM where the overlay frame is FP16 scRGB too). This file never runs in DWM hook mode; there the
// hook runs the same layer itself (dwm_hook/hook_fald.h): the core, starfield and LED lag (panel clock, settle
// hold), out of the same HLSL and the same panel-file reader.
// Design + measurements: DLC/docs/fald-shader-design.md, DLC/docs/fald-spatial-probe-2026-09-10.md.
// The per-panel parameter file (*.bin) is produced by `python -m dlc.fald.export <fit.json> <out.bin>`
// (layout documented there); the shaders live in shared/fald_shader.h — shared with the DWM hook, so both
// render paths run the same HLSL.
#pragma once
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <d3d11.h>
#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

// The panel parameter file and the pure functions over it live in shared/ so the DWM hook parses
// the same bytes with the same code (FaldPanelParams, LoadFaldPanelParams, the boost helpers,
// FALD_CB_BYTES, the transfer / boost-rule constants).
#include "../shared/fald_panel.h"
#include "../shared/fald_exempt.h"   // FaldExemptRect: DesktopLUT's own windows, exempt from the FALD views
#include "../shared/fald_core_governor.h"   // the core layer's rate-cap governor (FaldResources::coreGov)
#include "../shared/fald_change.h"          // the change-driven path: touched zones, the rules, the argument slots
#include "../shared/fald_clock_rest.h"      // the panel clock at rest: its buffers and their readback (FaldResources::clkRest)
#include "../shared/fald_conv_tune.h"       // the conv pass's variant auto-tune (FaldResources::convTune)

struct MonitorContext;
struct FaldSettings;
struct FaldStarfieldSettings;
struct FaldResources;

// Starfield balancing (EXPERIMENT, default off; work guide ticket S1). The complete rules: the header above
// g_faldStarStatSource in fald_shader.h = the module docstring of DLC dlc/fald/starfield.py (the reference). In short:
// a zone with star-like content (a small lit area ABOVE the zone's background, and no line) has its peak pulled part of the way
// (`even`, log domain) toward the local TARGET = exp(mean + targetSigma std of ln peak) of the star-like peaks around it
// (tapered window, flank zones of a straddling star excluded), never below keepNits, optionally under an absolute
// ceiling (nothing is brightened: the lift was retired 2026-10-26); solid content protects its neighbourhood through a tapered field (`reach` zones fully, one more at
// half) that is interpolated per pixel; per pixel ONE hue-preserving scale, only as far as the pixel's own zone is a star
// zone (its gate), the zone fields bilinear between zone centres. The balanced frame is what the rest of the layer sees
// (statistic rounds, boost flags, Correct, output). Off = no resources, no dispatches, the shaders' results bit-identical.
// AUTO (FaldStarfieldSettings::autoTune): areaLo / areaHi / reach / evenReach / keepNits come from the panel file
// (shared/fald_starfield.h FaldStarfieldResolve), resolved by the HOST on either path — here per run (FaldRunPasses), for the
// hook where the tuning tail is packed (dwm_inject.cpp); the passes and the DLL only ever see the values in effect.
// Limits of the two reaches: FALD_STAR_EVEN_REACH_MAX (12) and FALD_STAR_REACH_MAX (4), in shared/fald_starfield.h beside
// the one clamp both paths run.
// Clamp every field to its documented range (NaN -> the default; area / neighbour pairs kept ordered lo <= hi):
// shared/fald_starfield.h FaldSanitizeStarfieldFields, the same clamp the hook applies to the tuning tail.
void FaldStarfieldClamp(FaldStarfieldSettings& s);

// Temporal drive state ("LED lag"): constants, the time law, the panel clock, the settle hold and the per-run
// orchestration live in shared/fald_temporal.h — ONE implementation for this path and the DWM hook. FaldResources
// derives from FaldTemporalState (below), so r->clkIndex etc. and FaldPanelClockStep(r, ...) work as before.
#include "../shared/fald_temporal.h"

// The panel parameter file itself — FaldPanelParams, LoadFaldPanelParams, the header peeks, the boost helpers and
// FaldTransferMatchesMode / FaldLatticeFits — is shared with the DWM hook: see shared/fald_panel.h, included above.


// Per-monitor GPU resources (heap-owned by MonitorContext::fald; released with the monitor's D3D
// resources and on resize — recreated lazily on the next frame).
struct FaldResources : FaldTemporalState {   // the temporal bookkeeping fields: shared/fald_temporal.h
    FaldPanelParams params;
    std::wstring paramsPath;
    unsigned int reloadSeq = 0;              // FaldSettings::reloadSeq the resources were built for
    unsigned long long fileSize = 0, fileMtime = 0;   // stamp of the params file at Build (re-export in place -> rebuild)
    unsigned int fileCheckCounter = 0;       // frames since the stamp was last polled
    int width = 0, height = 0;
    bool builtForHdr = false;                // monitor mode the resources were built for (transfer check)
    bool refusedByFile = false;              // the last Build failed on the FILE (unreadable, bad header, transfer/mode
                                             // mismatch, lattice does not fit): deterministic until the file, the path,
                                             // the mode or reloadSeq changes — no periodic re-read, no awake overlay
    bool valid = false;
    std::string lastError;
    // Why the layer does not run (dwm_hook_config.h DwmHookFaldRefusal: NO_FILE, BAD_FILE, LATTICE, BUILD_FAILED; NONE once
    // built), published in the core status word like the hook's (FaldCoreGovPublish, DwmHookFaldCoreExtra bits 24-27);
    // publishedRefusal = what was published last (0xFFFFFFFF = nothing yet): published on a change only.
    uint32_t refusal = 0;
    uint32_t publishedRefusal = 0xFFFFFFFFu;
    // full-resolution intermediate: the main shader renders here, the FALD pixel pass reads it
    ID3D11Texture2D* inter = nullptr;
    ID3D11RenderTargetView* interRTV = nullptr;
    ID3D11ShaderResourceView* interSRV = nullptr;
    // LED lag's panel clock: its B_true map of this run (written by the clock pass, read by both rounds' kernels)
    ID3D11Texture2D* driveFiltTex = nullptr; ID3D11UnorderedAccessView* driveFiltUAV = nullptr; ID3D11ShaderResourceView* driveFiltSRV = nullptr;
    // (stateValid, temporalMode, the settle hold, dt: FaldTemporalState)
    // panel clock (temporal mode 3): four cols x rows R32F textures, created on the first frame the mode is on and
    // released when it goes off (mode 0 never sees them). clkState[p] = the LED state of parity clock p (advanced in
    // place by the clock pass), clkPrev = the previous frame's round-1 instantaneous drives (every tick's target),
    // clkEst = this frame's map for the estimate kernel (the one for the real-spread kernel reuses driveFiltTex).
    // stateValid = the clocks hold a committed state. (The clock's time law and its fields: FaldTemporalState.)
    ID3D11Texture2D* clkStateTex[2] = {}; ID3D11UnorderedAccessView* clkStateUAV[2] = {}; ID3D11ShaderResourceView* clkStateSRV[2] = {};
    ID3D11Texture2D* clkPrevTex = nullptr; ID3D11UnorderedAccessView* clkPrevUAV = nullptr; ID3D11ShaderResourceView* clkPrevSRV = nullptr;
    ID3D11Texture2D* clkEstTex = nullptr;  ID3D11UnorderedAccessView* clkEstUAV = nullptr;  ID3D11ShaderResourceView* clkEstSRV = nullptr;
    FaldClockRestGpu clkRest;              // the clock at rest (shared/fald_clock_rest.h): made with the clock textures
    bool clkFailLogged = false;
    unsigned int clkRetryCounter = 0;        // frames since the clock textures failed to create (retry every ~300, like Build)
    // panel tables
    ID3D11Texture2D* curveTex = nullptr;   ID3D11ShaderResourceView* curveSRV = nullptr;
    // the conv pass's kernel tables, re-laid out for its variant (shared/fald_panel.h FaldConvTableLayout; one float view
    // at t2 / t3, one float4 view of the same buffer at t36 / t37)
    // The conv pass's kernel tables for EVERY variant (shared/fald_conv_tune.h: the auto-tune times them all and switches
    // exactly): these arrays own them; kTrueBuf / kTrueSRV / kTrue4SRV (and kEst) below ALIAS the variant in use
    // (SelectConvVariant), so the passes bind as before.
    ID3D11Buffer* kTrueBufV[FALD_CONV_TUNE_VARIANTS] = {}; ID3D11ShaderResourceView* kTrueSRVV[FALD_CONV_TUNE_VARIANTS] = {}; ID3D11ShaderResourceView* kTrue4SRVV[FALD_CONV_TUNE_VARIANTS] = {};
    ID3D11Buffer* kEstBufV[FALD_CONV_TUNE_VARIANTS] = {};  ID3D11ShaderResourceView* kEstSRVV[FALD_CONV_TUNE_VARIANTS] = {};  ID3D11ShaderResourceView* kEst4SRVV[FALD_CONV_TUNE_VARIANTS] = {};
    ID3D11Buffer* kTrueBuf = nullptr;      ID3D11ShaderResourceView* kTrueSRV = nullptr; ID3D11ShaderResourceView* kTrue4SRV = nullptr;   // (aliases)
    ID3D11Buffer* kEstBuf = nullptr;       ID3D11ShaderResourceView* kEstSRV = nullptr;  ID3D11ShaderResourceView* kEst4SRV = nullptr;    // (aliases)
    unsigned int convVariant = 0;          // the variant in use: 0..3 <-> 1 / 2 / 4 / 8 sub-offsets per thread (the policy's, the cache's or the tuned one)
    // the auto-tune: scratch outputs of its timed dispatch (written, never read), its own timing ring (a slot per timed
    // dispatch, read a few runs later), the tuner, the cache key and whether the result was stored
    ID3D11Texture2D* tuneTrueTex = nullptr;   ID3D11UnorderedAccessView* tuneTrueUAV = nullptr;   ID3D11ShaderResourceView* tuneTrueSRV = nullptr;
    ID3D11Texture2D* tuneEstTex = nullptr;    ID3D11UnorderedAccessView* tuneEstUAV = nullptr;    ID3D11ShaderResourceView* tuneEstSRV = nullptr;
    ID3D11Texture2D* tuneFieldsTex = nullptr; ID3D11UnorderedAccessView* tuneFieldsUAV = nullptr; ID3D11ShaderResourceView* tuneFieldsSRV = nullptr;
    FaldCoreTiming tuneTiming;
    FaldConvTuner convTune;
    std::string convTuneKey;
    bool convTuneStored = false;
    bool gainFused = false;                // FaldGainBlurFused at Build: passes 2b + 2c in one dispatch into gainB (gainA unused)
    // per-frame fields
    ID3D11Texture2D* driveTex = nullptr;   ID3D11UnorderedAccessView* driveUAV = nullptr;  ID3D11ShaderResourceView* driveSRV = nullptr;
    ID3D11Texture2D* bTrueTex = nullptr;   ID3D11UnorderedAccessView* bTrueUAV = nullptr;  ID3D11ShaderResourceView* bTrueSRV = nullptr;
    ID3D11Texture2D* bEstTex = nullptr;    ID3D11UnorderedAccessView* bEstUAV = nullptr;   ID3D11ShaderResourceView* bEstSRV = nullptr;
    // the same two PACKED with their flat response, (B_true, flat, B_est, flat) RGBA32F (fald_shader.h t39): what
    // SampleFields and the gain passes read, one sample / load for the four; the conv pass writes it next to the two above
    ID3D11Texture2D* fieldsTex = nullptr;  ID3D11UnorderedAccessView* fieldsUAV = nullptr; ID3D11ShaderResourceView* fieldsSRV = nullptr;
    // gain on the fine grid (pass 2b) and its blurred version (pass 2c, ping-pong)
    ID3D11Texture2D* gainATex = nullptr; ID3D11UnorderedAccessView* gainAUAV = nullptr; ID3D11ShaderResourceView* gainASRV = nullptr;
    ID3D11Texture2D* gainBTex = nullptr; ID3D11UnorderedAccessView* gainBUAV = nullptr; ID3D11ShaderResourceView* gainBSRV = nullptr;
    // flat-lattice response of both kernels (computed once at build): a flat field must give gain 1
    ID3D11Texture2D* flatTrueTex = nullptr; ID3D11UnorderedAccessView* flatTrueUAV = nullptr; ID3D11ShaderResourceView* flatTrueSRV = nullptr;
    ID3D11Texture2D* flatEstTex = nullptr;  ID3D11UnorderedAccessView* flatEstUAV = nullptr;  ID3D11ShaderResourceView* flatEstSRV = nullptr;
    // black-frame LED boost, one set per statistic round (kept apart so a dump shows both): the per-zone non-black
    // flag (cols x rows, 0/1) the statistic pass writes, and the reduce pass's 2x1 result ([0] boost, [1] zone count).
    // The LUT buffer ((first zone count, boost) pairs) exists only when the panel file carries a LUT.
    ID3D11Texture2D* activeTex[2] = {}; ID3D11UnorderedAccessView* activeUAV[2] = {}; ID3D11ShaderResourceView* activeSRV[2] = {};
    ID3D11Texture2D* boostTex[2] = {};  ID3D11UnorderedAccessView* boostUAV[2] = {};  ID3D11ShaderResourceView* boostSRV[2] = {};
    ID3D11Buffer* boostLutBuf = nullptr; ID3D11ShaderResourceView* boostLutSRV = nullptr;
    // the statistic pass's non-black zone counters, one per round (zeroed at creation; + (new - old) per finished zone)
    ID3D11Buffer* boostCountBuf = nullptr; ID3D11UnorderedAccessView* boostCountUAV = nullptr;
    // The change-driven path (shared/fald_change.h). Round 0's own drive / fields (round 1's are the textures above,
    // which the dump and the tests read as before); the touched-zone list the sweeps read on the partial path; the change
    // flags the sweeps and the panel clock's pass set and the decide pass reads; the indirect arguments the decide pass
    // writes; what the previous run left behind.
    ID3D11Texture2D* drive0Tex = nullptr; ID3D11UnorderedAccessView* drive0UAV = nullptr; ID3D11ShaderResourceView* drive0SRV = nullptr;
    ID3D11Texture2D* bTrue0Tex = nullptr; ID3D11UnorderedAccessView* bTrue0UAV = nullptr; ID3D11ShaderResourceView* bTrue0SRV = nullptr;
    ID3D11Texture2D* bEst0Tex = nullptr;  ID3D11UnorderedAccessView* bEst0UAV = nullptr;  ID3D11ShaderResourceView* bEst0SRV = nullptr;
    ID3D11Texture2D* fields0Tex = nullptr; ID3D11UnorderedAccessView* fields0UAV = nullptr; ID3D11ShaderResourceView* fields0SRV = nullptr;
    ID3D11Texture2D* gain0Tex = nullptr;  ID3D11UnorderedAccessView* gain0UAV = nullptr;  ID3D11ShaderResourceView* gain0SRV = nullptr;
    ID3D11Buffer* zoneListBuf = nullptr; ID3D11ShaderResourceView* zoneListSRV = nullptr;   // dynamic, cols * rows uints
    ID3D11Buffer* changeFlagsBuf = nullptr; ID3D11UnorderedAccessView* changeFlagsUAV = nullptr;   // FALD_CHANGE_FLAGS + cols * rows
                                           // uints, zeroed: the flags, then the fused star graph's zone stamps (fald_change.h)
    ID3D11Buffer* argsLateBuf = nullptr; ID3D11UnorderedAccessView* argsLateUAV = nullptr;   // the LATE arguments (fald_change.h)
    ID3D11Buffer* argsBuf = nullptr; ID3D11UnorderedAccessView* argsUAV = nullptr;   // FALD_ARGS_BYTES, raw, indirect
    uint32_t runMode = 0;                  // CB word 79 of the next FillCB (fald_shader.h runMode)
    bool stateComplete = false;            // the previous run left every texture of a complete run (FaldChangeInputs)
    bool fieldsStand = false;              // a full or partial run's textures stand for this panel / size: a held run (the
                                           // rate-cap governor's) corrects the new frame with them; false after a build, idle
    bool heldPending = false;              // last run was held back by the rate-cap governor: static desktops need a deferred full run
    unsigned long long heldRuns = 0;       // the runs that kept the fields (the governor's cap; the log, the tests)
    unsigned long long lastSettingsKey = 0, lastFrameKey = 0;   // of the previous run
    uint32_t lastTrueMap = 0xFFFFFFFFu, lastEstMap = 0xFFFFFFFFu;   // the maps (FaldDriveMap) its kernels read: a run whose
                                           // routing differs (a panel-clock seed / the first clock run after it) is full
    bool lastPartial = false;              // the previous run took the partial path (the dump, the tests)
    std::vector<uint32_t> touched;         // the touched-zone list of the current run
    // zone sweeps (work guide C14; fald_shader.h above ZoneSlices): slices per zone, and for a lattice of more than one
    // the slice partials the statistic / S0 passes write and their combine variants fold (u2); null for one slice
    unsigned int zoneSlices = 1;
    ID3D11Buffer* zonePartBuf = nullptr; ID3D11UnorderedAccessView* zonePartUAV = nullptr;
    // starfield balancing: five zone textures (created on the first frame the option is on, released when it goes off;
    // all cols x rows RGBA32F; channel layout = the rules header in fald_shader.h). S0 writes stat (peak, gate,
    // sparse, solid) and bg; S1 writes w (wt = target weight, wt * ln peak, flank flag, gate) and plan2; S2 writes plan
    // (w0_field, ln target, 0, ln peak). The statistic rounds and the pixel pass read plan (t15) and plan2 (t18).
    // gate: 0 = no star zone, 1 = fully one, continuous between.
    ID3D11Texture2D* starStatTex = nullptr; ID3D11UnorderedAccessView* starStatUAV = nullptr; ID3D11ShaderResourceView* starStatSRV = nullptr;
    ID3D11Texture2D* starWTex = nullptr;    ID3D11UnorderedAccessView* starWUAV = nullptr;    ID3D11ShaderResourceView* starWSRV = nullptr;
    ID3D11Texture2D* starPlanTex = nullptr; ID3D11UnorderedAccessView* starPlanUAV = nullptr; ID3D11ShaderResourceView* starPlanSRV = nullptr;
    // bg = (ln b, the brightest pixel's index ly * zw + lx, lit sum, area), b = the zone's background, area = the feature's
    // lit area in px^2 after the cross-border probe (S0 -> S1; evidence in the dump)
    ID3D11Texture2D* starBgTex = nullptr;   ID3D11UnorderedAccessView* starBgUAV = nullptr;   ID3D11ShaderResourceView* starBgSRV = nullptr;
    // plan2 = the second field texture the pixels read: (ln b, tapered protection `near`, gate, w) — .xy
    // bilinear (a pull never goes below the background; the protection is applied per pixel), .z nearest (own-zone gate)
    ID3D11Texture2D* starPlan2Tex = nullptr; ID3D11UnorderedAccessView* starPlan2UAV = nullptr; ID3D11ShaderResourceView* starPlan2SRV = nullptr;
    // The FUSED star graph (the rules above g_faldStarFuseSource in fald_shader.h): S0 and round 0's statistic in one sweep,
    // then round 0's balanced sweep over the zones Balance can change alone. Its buffers live and die with the textures above
    // and are OPTIONAL: without them (or its shaders, or above FALD_STAR_FUSE_ZONES_MAX zones) the starfield runs unfused.
    // starGate = per zone the threshold below which Balance is the identity, the word "some zone acts", per zone the act flag
    // (FaldStarGateWords uints; S3 writes it, both statistic rounds and the pixel pass read it at t20); starList = the zones
    // S3 lists for round 0's balanced sweep (bound over t38 there); starPart = S0F's slice partials (zones of several slices
    // only: FaldStarPartRecords, u2 of the SLICE variant, t21 of the COMBINE one).
    ID3D11Buffer* starGateBuf = nullptr; ID3D11UnorderedAccessView* starGateUAV = nullptr; ID3D11ShaderResourceView* starGateSRV = nullptr;
    ID3D11Buffer* starListBuf = nullptr; ID3D11UnorderedAccessView* starListUAV = nullptr; ID3D11ShaderResourceView* starListSRV = nullptr;
    ID3D11Buffer* starPartBuf = nullptr; ID3D11UnorderedAccessView* starPartUAV = nullptr; ID3D11ShaderResourceView* starPartSRV = nullptr;
    uint32_t starRunSeq = 0;                 // CB word 86: the number of the run for the zone stamps, + 1 per fused run (held runs
                                             // keep it), never 0 in one
    uint32_t starFuse = 0;                   // CB word 85 of the current run: 0 unfused, 1 fused, 2 fused and held
    bool starOn = false;                     // the balancing runs this frame (setting on AND the textures exist): CB word 35
    bool starFailLogged = false;
    unsigned int starRetryCounter = 0;       // frames since the star textures failed to create (retry every ~300, like Build)
    FaldStarPanelFacts starFacts;            // what AUTO reads of `params` (fald_panel.h FaldStarPanelFactsFrom): made once at
                                             // Build — it walks kTrue —, {} (= the v1 numbers) after ReleaseAll
    struct StarCB {                          // the settings IN EFFECT of the last FaldRunPasses: AUTO resolved, clamped (CB
                                             // words 52-65, the settings key, the dump)
        float even = 0.8f, targetGain = 1.0f, capNits = 0.0f;
        float strength = 1.0f, areaLo = 40.0f, areaHi = 160.0f, peakHi = 0.0f;
        float nbLo = 0.15f, nbHi = 0.30f; uint32_t reach = 2, evenReach = 8;
        float targetSigma = 0.0f, keepNits = 100.0f;
    } star;
    // The always-on core KC5 (FaldSettings::coreMode; shared/fald_core2.h): its zone / fine textures exist while it runs;
    // core2On = this run applies it (b3 flags, t41 / t48, the round-0 statistics).
    struct FaldCore2* core2 = nullptr;
    bool core2On = false;
    uint32_t core2Flags = 0;                 // FaldCore2FlagsOfMode(FaldSettings::coreMode) of this run (0 = C)
    // The core layer's rate-cap governor (shared/fald_core_governor.h): the full path's GPU time per run (coreTiming:
    // timestamp queries read a few runs later) against 15 % of the refresh interval; capped = the full path every
    // `spacing`, held runs (the pixel pass on the standing fields) in between. Published by FaldCoreGovPublish.
    FaldCoreGovernor coreGov;
    FaldCoreTiming coreTiming;
    uint32_t coreGovPublishedGen = 0xFFFFFFFFu;
    ID3D11Buffer* cb = nullptr;
    // The CB's contents as last written (FillCB skips a Map that would write the same 80 words; invalid after a build,
    // a release, a failed Map).
    uint32_t cbShadow[FALD_CB_BYTES / 4u] = {};
    bool cbShadowValid = false;
    // The conv variants whose tables could not be made on demand (bit v; not retried for this build), and the auto-tune's
    // scratch likewise (EnsureConvVariantBuffers / EnsureConvTuneScratch: only the variant in use is built with the panel
    // tables; the others and the scratch exist only while the tuner times them).
    uint32_t convVariantFailed = 0;
    bool tuneScratchFailed = false;
    // The caller's identity of what made the intermediate at the previous run (FaldRunPasses passKey; 0 = unknown): the
    // Desktop Duplication rects are a frame difference only between two runs whose main pass is the same function.
    unsigned long long lastPassKey = 0;
    uint32_t debugMode = 0;
    uint32_t pedMode = 0;                    // FaldSettings::pedMode at the last FaldRunPasses (GUI toggle)
    unsigned long long framesRun = 0;
    unsigned int retryCounter = 0;     // frames since the last failed Build (retry every few seconds)
    std::string lastLoggedError;       // log each distinct failure once
};

// Diagnostic trace (appends "<ms> [tid] msg" to fald_trace.log next to the exe; thread-safe, cheap; the
// file rolls over to fald_trace.old.log at 1 MB). Off unless DLUT_FALD_TRACE=1 is in the environment (read once per
// process): a normal run never opens the file. g_faldTraceOverride: -1 = the environment, 0 = off, 1 = on (tests only).
void FaldTrace(const char* msg);
extern int g_faldTraceOverride;

// Process-global shaders (compiled in InitD3D via InitFaldShaders; released in ReleaseFaldShaders).
bool InitFaldShaders();
// The HLSL the overlay path compiles: by default the sources of shared/fald_shader.h (InitFaldShaders). A test swaps in
// another set — the frozen pre-fractional-pitch copy (tests/fald_shader_legacy.h) — to hold the current shaders to it
// bit for bit on integer lattices. Release the shaders (ReleaseFaldShaders) before compiling another set.
struct FaldShaderSources {
    const char* common; const char* stat; const char* conv; const char* gain; const char* blur; const char* gainBlur;
    const char* panelClock; const char* starStat; const char* starWeight; const char* starPlan; const char* decide;
    const char* zoneCombineDefine; const char* pixel;
    // the fused star graph (S0F with its two variants' defines, S3), optional: a set that leaves them null — the frozen one —
    // has no such passes and its starfield runs unfused (FaldResources::starFuse 0)
    const char* starFuse = nullptr; const char* starFuseSliceDefine = nullptr; const char* starFuseCombineDefine = nullptr;
    const char* starList = nullptr;
};
FaldShaderSources FaldDefaultShaderSources();
bool InitFaldShadersFrom(const FaldShaderSources& src);
void ReleaseFaldShaders();
bool FaldShadersReady();

// Render-thread API.
// Ensure the monitor's resources exist for (settings.paramsPath, ctx->width/height); returns true when
// the layer can run this frame. Logs and returns false (once per distinct error) otherwise. Rebuilds
// when the path changes, when runtime.set_fald_params re-sets it (settings.reloadSeq), or when the
// file's size/mtime changes (polled every ~2 s) — a panel file re-exported in place is picked up.
bool FaldEnsureResources(MonitorContext* ctx, const FaldSettings& settings);
// True when the layer is configured but its panel file was refused for THIS path / reloadSeq / mode and the file
// is unchanged since: the render loop must not keep the overlay awake for it (render thread only). A new
// set_fald_params / GUI path (reloadSeq or path change), a mode switch or a resize retries.
bool FaldLayerRefused(const MonitorContext* ctx, const FaldSettings& settings);
// Run the compute passes on ctx->fald->inter and draw the corrected frame into finalRT.
// Handles a pending debug dump (ctx->faldDumpRequested): the fields + input frame before the pixel
// pass, the OUTPUT frame (fald_out.*) after it. newContent = the frame is a NEW desktop frame (not a re-process
// of the cached one, not a cursor-only update, not a settle frame): with a temporal drive state it re-arms the
// settle hold (FaldSettlePending), so a static desktop keeps re-running the layer for ~5 tau.
// Starfield balancing (FaldSettings::star) recomputes its zone plan from ctx->fald->inter on EVERY call — new frame,
// C2 re-process and settle frame alike (the plan is a stateless function of the source frame the caller left there).
// frameKey = the caller's identity of the frame in ctx->fald->inter (equal keys = bit-identical frames; 0 = unknown).
// rects / numRects (shared/fald_change.h, the change-driven path): the frame regions that changed since the previous run
// — the caller's promise that nothing outside them differs from the frame of the previous run. numRects < 0 = unknown
// (every pass runs); 0 = nothing changed. Without rects, a run without new content on the frame of the previous run
// (frameKey equal) is taken as "nothing changed". When the rules allow it (FaldChangeDecide) the sweeps run on the touched
// zones only and the GPU decides what else has to run (the decide pass + indirect dispatches); the pixel pass draws the
// whole target as always (this path's swap chain gets a whole frame per present). Bit for bit the full run.
// frameChanged / frameChangedOffset (fald_change.h changeFlags[3]): a buffer whose uint at that byte offset the GPU set to
// 1 when the pass that made the intermediate changed the whole frame this present (the dynamic tone map's peak moved:
// shared/peak_detect.h, the smoothing pass's draw arguments + PEAK_ARGS_MOVED_OFFSET) and 0 when it is the same function
// as at the previous run; null = the caller knows the pass is the same function whenever the key is equal (static). On a
// partial run the layer copies it into its change flags (GPU to GPU) and a decide pass orders full sweeps when set.
// passKey: the identity of the MAIN pass that made the intermediate (its constant buffer, cube, dynamic peak on / off — not
// the image): the rects are a difference between the previous run's intermediate and this one only when both were made by
// the same pass, so they count only when passKey equals the previous run's (0 = unknown: never; FALD_PASS_KEY_TRUSTED, the
// default = the caller vouches for the rects as before). Every run records its passKey for the next one.
#define FALD_RUN_HAS_FRAME_KEY 1
#define FALD_RUN_HAS_RECTS 1
#define FALD_RUN_HAS_FRAME_CHANGED 1
#define FALD_RUN_HAS_PASS_KEY 1
static const unsigned long long FALD_PASS_KEY_TRUSTED = ~0ull;
void FaldRunPasses(MonitorContext* ctx, ID3D11RenderTargetView* finalRT, bool newContent = true, unsigned long long frameKey = 0,
                   const FaldChangeRect* rects = nullptr, int numRects = -1, ID3D11Buffer* frameChanged = nullptr,
                   unsigned int frameChangedOffset = 0, unsigned long long passKey = FALD_PASS_KEY_TRUSTED);
// A captured frame went by without a layer run (render.cpp's early returns after AcquireNextFrame): its Desktop
// Duplication rects never reached the layer, so the next run's rects do not cover everything that changed since the run
// before — that run must not take the change-driven path. Touches nothing else (the LED-lag state, the fields stand).
void FaldLayerMissedFrame(MonitorContext* ctx);
// The overlay's conv auto-tune cache file (next to the INI; the test seam's path when set; empty = none): the host reads
// it for the DWM hook's conv hint (src/dwm_inject.cpp), the hook itself never touches a file.
std::string FaldConvTuneCacheFile();
// Moves each time this process stored a record there (any thread): the host re-reads the file only when it moved.
uint32_t FaldConvTuneCacheGeneration();
// True while the temporal drive state still owes settle frames after the last content change (render thread).
// The render loop then re-runs ONLY the FALD passes on the layer's own intermediate (the main pass output of the
// last frame) and presents — no Desktop Duplication read (the released frame texture is not a valid source; HW
// 2026-09-17: re-processing it every frame flickered black), no main pass.
bool FaldSettlePending(const MonitorContext* ctx);
// The layer did not run this frame (disabled, refused, hook mode, wrong format): forget the temporal state and the
// settle hold. HW-relevant (design review 2026-09-17): a state kept across a layer-OFF period would blend the new
// content with the OLD content's drives when the layer comes back on a static desktop, and nothing would settle it.
void FaldLayerIdle(MonitorContext* ctx);
void FaldReleaseResources(MonitorContext* ctx);

// The core layer's rate-cap governor, process-wide inputs (render thread reads): the INI force key ([General]
// FaldCoreForce=1: never capped) and the status per monitor and mode (src/fald_core_status.h reads both paths).
extern std::atomic<bool> g_faldCoreForce;
// extra: the conv variant / auto-tune state / core mode word (dwm_hook_config.h DwmHookFaldCoreExtra; 0 = unknown).
void FaldCoreGovPublish(int monitorIndex, bool hdr, const FaldCoreGovernorStatus& st, uint32_t extra = 0);

// Test seam (tests/test_fald_hw.cpp FALD_HW_PROFILE_CORE=1): a hook called before and after every GPU command of
// FaldRunPasses, so a harness can put timestamp queries around each pass. Null in production: one pointer test per pass.
enum FaldCorePass : unsigned int {
    FALD_PASS_STAR_S0 = 0, FALD_PASS_STAR_S1, FALD_PASS_STAR_S2, FALD_PASS_CLOCK,
    FALD_PASS_STAT0, FALD_PASS_CONV0, FALD_PASS_GAIN0, FALD_PASS_BLURH0, FALD_PASS_BLURV0, FALD_PASS_COPY0,
    FALD_PASS_STAT1, FALD_PASS_CONV1, FALD_PASS_GAIN1, FALD_PASS_BLURH1, FALD_PASS_BLURV1, FALD_PASS_COPY1,
    FALD_PASS_COMMIT, FALD_PASS_PIXEL, FALD_PASS_DECIDE_S, FALD_PASS_DECIDE0, FALD_PASS_DECIDE1,
    FALD_PASS_STAR_S3,                     // the fused star graph's zone gate + list (its S0F counts as FALD_PASS_STAR_S0)
    FALD_PASS_COUNT
};
const char* FaldCorePassName(unsigned int pass);
struct FaldCorePassHook {
    virtual void Before(ID3D11DeviceContext* ctx, unsigned int pass) = 0;
    virtual void After(ID3D11DeviceContext* ctx, unsigned int pass) = 0;
};
extern FaldCorePassHook* g_faldCorePassHook;
#define FALD_CORE_HAS_PASS_HOOK 1

// DesktopLUT's own windows, exempt from the FALD views (shared/fald_exempt.h): the host's list in desktop pixels (the GUI
// thread sets it while a view is on, empty otherwise; FaldRunPasses and the hook's shared config read it). Any thread.
// Set returns true when the list changed.
bool FaldSetExemptRects(const std::vector<FaldExemptRect>& desktop);
std::vector<FaldExemptRect> FaldExemptRects();

// Hardware cursor rect & visibility query on a monitor (CP4): feeds cursor-zone awareness for FALD
// without altering the frozen default FALD pipeline.
struct FaldCursorHint {
    bool visibleOnMonitor = false;
    int left = 0, top = 0, right = 0, bottom = 0;   // monitor-local pixel rect, clamped to [0..monW, 0..monH]
    int hotX = 0, hotY = 0;                         // monitor-local hotspot
};
bool QueryCursorRectOnMonitor(int monLeft, int monTop, int monW, int monH, FaldCursorHint& out);
