// DesktopLUT - fald_panel.h
// The FALD panel parameter file (*.bin, produced by `python -m dlc.fald.export`) and the pure
// functions over it. Shared by the host (src/fald.cpp, overlay path) and the DWM hook
// (dwm_hook/hook_fald.cpp), so there is ONE parser of the file format: the two paths are compared
// bit for bit against each other and against the DLC reference (dlc/fald/gpuemu.py), which only
// means something while they read the file the same way.
//
// Standalone: no D3D, no host internals, no hook internals. Windows headers are used only for the
// wide-char path type.
#pragma once
#include <stdint.h>
#include <string>
#include <vector>

// Constant-buffer size shared by the host's FillCB (src/fald.cpp), the hook's FillCB
// (dwm_hook/hook_fald.cpp) and cbuffer FaldCB (shared/fald_shader.h): 88 words (76-79: the lattice extent + pads,
// fractional zone pitch, docs/fald-fractional-pitch.md; words 0-75 are what the 304-byte buffer held; 80-87: the P10 zone
// statistic of an FLD5 file + pads — words 0-79 are exactly what the 320-byte buffer held).
constexpr unsigned int FALD_CB_BYTES = 352;

// Zone lattice extent limit (docs/fald-fractional-pitch.md): a lattice is at most this many pixels on each axis. The
// panel file's extent word (31) packs both axes in 16 bits each, and the shaders' integer zone math (2 * 512 * 65535)
// stays inside 32 bits. No D3D11 frame comes near it (16384).
constexpr unsigned int FALD_LATTICE_MAX_PX = 65535;

// Panel-file signal transfer (FLD3 header word 40; see FaldPanelParams::transfer).
constexpr uint32_t FALD_TRANSFER_PQ = 0;      // HDR: PQ codes (FLD1/FLD2 files are implicitly PQ)
constexpr uint32_t FALD_TRANSFER_GAMMA = 1;   // SDR under ACM: gamma-encoded codes, panel EOTF = power law

// Black-frame LED boost (FLD4 panel files; DLC FaldParams.boost_lut, work guide C12): the panel
// firmware multiplies every LED drive by a staircase function of the number of NON-BLACK zones of
// the frame it receives. At most this many steps fit the file's fixed-size block.
constexpr unsigned int FALD_BOOST_MAX_STEPS = 24;
// The range of one step's LED factor (2026-10-19; 0.5..2 before). A step BELOW 1 is a panel that SUPPRESSES small
// highlights (27-inch 1152-zone class: a 1 % window reaches 0.35-0.6 x mid-APL, zoo research 2026-10-19 §3). The factor
// multiplies B_true only; the inverse divides by max(B_true, 1e-9), so any positive step is numerically safe — the
// range is the layer's gain clamp (export default 0.25..4): a step beyond it would only drive every gain into the clamp.
// Old exes refuse a step outside 0.5..2 (fail safe); every file inside it loads as before.
constexpr float FALD_BOOST_STEP_MIN = 0.25f;
constexpr float FALD_BOOST_STEP_MAX = 4.0f;
// Which zones the firmware counts as NON-BLACK (FLD4 word 53, CB word 72; DLC FaldParams.boost_rule,
// work guide C12b). Both rules share the LIT criterion; 0 = LIT-or-DIM (every FLD4 file before
// 2026-09-20: the word was reserved, zero), 1 = LIT-or-MEAN (the 2026-09-20 refit over all 64 meter
// + camera observations; LIT-or-DIM miscounts 4 of them).
constexpr uint32_t FALD_BOOST_RULE_DIM = 0;
constexpr uint32_t FALD_BOOST_RULE_MEAN = 1;

// The zone statistic (FLD5 panel files, words 42-46; DLC FaldParams.stat_kind, work guide P10; CB word 80). Every
// FLD1-FLD4 file is the AREA law min(peak, sum_lit / A0). FLD5 = the CONTEXT statistic ("ctxpow"): the zone's background
// unlocks its brightest pixel — m = geometric mean over ALL the zone's pixels of max(s, ctxEps), w = m / (ctxM0 + m),
// gamma = ctxGLit + (1 - ctxGLit)(1 - w), stat = peak * min(1, sum_lit / (A0 * peak))^gamma, drive = max(DriveOf(stat),
// ctxFloor * (1 - w) * DriveOf(peak)) (DLC gpuemu Emu._zone_drive_from_sums). An exe from before FLD5 refuses the magic.
constexpr uint32_t FALD_MAGIC5 = 0x464C4435u;   // 'FLD5' (104-word header: FLD4 + the zone statistic words 42-46)
constexpr uint32_t FALD_STAT_AREA = 0;
constexpr uint32_t FALD_STAT_CTXPOW = 1;

// Parsed panel parameter file.
struct FaldPanelParams {
    // The zone lattice (docs/fald-fractional-pitch.md): cols x rows zones over latW x latH px from (originX, originY); the
    // pitch latW / cols x latH / rows is RATIONAL. Zone c spans [FaldZoneEdge(c), FaldZoneEdge(c + 1)) — c * pitch rounded
    // to the nearest pixel edge — and a pixel belongs to the zone its centre lies in (FaldZoneOfPixel). cellW / cellH =
    // the WIDEST zone (ceil of the pitch; = the pitch for an integer lattice, the only kind before 2026-10-19: words 4/5).
    // latW / latH = cols * cellW / rows * cellH for an integer file, the extent word 31 of a fractional one.
    uint32_t cols = 0, rows = 0, sub = 0, cellW = 0, cellH = 0, originX = 0, originY = 0;
    uint32_t latW = 0, latH = 0;
    uint32_t reachTrueC = 0, reachTrueR = 0, reachEstC = 0, reachEstR = 0, curveN = 0;
    float white = 0, tmin = 0, area0 = 0, gainMin = 0, gainMax = 0, driveFloor = 0;
    float w[3] = { 0, 0, 0 };                // channel shares of white (header words 16-18). Carried into the CB as
                                             // wR/wG/wB but UNUSED by the shaders: the inverse is as-if-white (the
                                             // pixel's max channel), and a per-channel pedestal is an open colour item
                                             // (work guide H2). Do not "use the weights" without that measurement.
    float curveLogMin = 0, curveLogMax = 0, estPhasePx = 0, estPhasePy = 0;
    float fadeLo = 0.004f, fadeHi = 0.03f;   // correction fades to identity where B_est < fadeHi (0 at fadeLo)
    float gainSmoothCells = 0.35f;           // Gaussian sigma of the gain low-pass, in cells (0 = off) — also the soft knee's ceiling B_est (C15; 0 = per-pixel again)
    float lumFadeLo = 0.5f, lumFadeHi = 5.0f; // pixel-luminance fade (as-if-white nits of the pixel's max channel):
                                             // the model has no baseline below ~1 nit (dark-halo probe 2026-09-12)
    float pedRGB[3] = { 1.0f, 1.0f, 1.0f };   // pedestal colour multipliers m_c on tmin (FLD2 words 32-34; sum w*m = 1).
                                             // FLD1 = white (1,1,1). Used only with FaldSettings::pedMode == 1.
    unsigned int pedModeFile = 0;            // FLD2 word 35: the mode the fit was validated with (informational)
    float chromaGain = 1.0f;                 // FLD2 word 36: strength of the COLOUR part of the pedestal term (channel mode)
    float chromaLo = -1.0f, chromaHi = -1.0f; // FLD2 words 37/38: its own pixel-luminance fade; -1/-1 = follow lumFade;
                                             // 0/0 = no pixel-luminance fade on the colour part (experiment knob)
    bool hasPedColour = false;               // FLD2/FLD3 file carrying a pedestal colour (words 32-35 non-zero)
    // Signal transfer of the panel-bound codes (FLD3 words 40/41; FLD1/FLD2 = PQ). 0 = PQ: the panel receives a
    // BT.2020 PQ code (HDR), as-if-white nits = rec2020_c x 80 nits of the scRGB frame. 1 = gamma: the panel
    // receives an 8/10-bit gamma-encoded code (SDR under Windows ACM, FP16 scRGB composition), as-if-white nits =
    // white x code^sdrGamma with code = sRGB_OETF(scRGB) (Windows' own scRGB -> SDR encode). DLC reference:
    // FaldParams.code_to_nits / scrgb_to_nits (dlc/fald/model.py). A file's transfer must match the monitor's
    // mode (Build refuses otherwise): an SDR fit decoded as PQ would be wrong by orders of magnitude.
    uint32_t transfer = FALD_TRANSFER_PQ;
    float sdrGamma = 0.0f;                   // the panel's own power-law EOTF exponent (transfer 1 only; measured by DLC)
    bool hasTransfer = false;                // FLD3/FLD4 file (the loader saw words 40/41)
    // Black-frame LED boost (FLD4 words 48-103; absent = no boost, the layer is then bit-identical to a build without
    // the term). Step function over the non-black zone FRACTION: the last step with lo <= fraction applies (below the
    // first step: 1.0) — DLC FaldModel.boost_of_fraction. It multiplies B_true only (the panel's own estimate does not
    // know it). A zone counts as non-black when it is LIT (more than boostLitFrac of its pixels above boostLitNits;
    // 0 = any pixel) or DIM (more than boostDimFrac of its pixels above boostDimNits) — as-if-white nits of the
    // pixel's brightest channel, on the frame the panel RECEIVES (DLC FaldModel.active_zone_fraction). boostRule
    // FALD_BOOST_RULE_MEAN (FLD4 word 53 = 1; words 54 / 55) replaces DIM by: the zone mean of nits^boostMeanGamma is
    // >= boostMeanThresh (C12b). A file with word 53 = 0 behaves exactly as before the word existed.
    uint32_t boostN = 0;                     // steps in use (0 = none)
    float boostLo[FALD_BOOST_MAX_STEPS] = {};   // zone fraction where step i starts, strictly ascending, 0..1
    float boostVal[FALD_BOOST_MAX_STEPS] = {};  // its LED boost, FALD_BOOST_STEP_MIN..MAX (0.25..4; < 1 = suppression)
    float boostLitNits = 0.35f, boostLitFrac = 0.0f, boostDimNits = 0.011f, boostDimFrac = 0.19f;
    uint32_t boostRule = FALD_BOOST_RULE_DIM;   // FALD_BOOST_RULE_*
    float boostMeanGamma = 0.62f, boostMeanThresh = 0.0693f;   // rule MEAN only (gamma in (0, 4], thresh > 0)
    bool hasBoost = false;                   // FLD4 file with a non-empty LUT
    // The zone statistic (FLD5 words 42-46; FALD_STAT_*). The defaults = the area law of every FLD1-FLD4 file (the ctx
    // words are then not read by the shaders); an FLD5 file always says FALD_STAT_CTXPOW with its four words.
    uint32_t statKind = FALD_STAT_AREA;
    float ctxM0 = 0.0f, ctxGLit = 0.0f, ctxFloor = 0.0f, ctxEps = 0.05f;
    std::vector<float> curve, kTrue, kEst;
};

// Resets `out` first: nothing of a previously loaded file (transfer, pedestal colour, optional words) survives.
bool LoadFaldPanelParams(const std::wstring& path, FaldPanelParams& out, std::string& err);
// The same parser over a file image already in memory (any alignment): LoadFaldPanelParams reads the file and calls
// this, and the DWM hook parses a panel file the host delivered live through shared memory with it (dwm_hook_config.h
// DwmHookFaldPanelBlob) - so a delivered file and the same file staged at injection give bit-identical params.
// Resets `out` first, like the loader (the tables keep their allocations, emptied); every check (and every error text)
// is the loader's. The hook parses straight from another process's section, so this reads the header words exactly
// once (into its own array) and bounds every table copy by `bytes`: memory written concurrently can change the values
// it copies, never what it reads.
bool ParseFaldPanelParams(const void* data, size_t bytes, FaldPanelParams& out, std::string& err);
// Cheap header peek: does the file at `path` carry a pedestal colour (FLD2, or FLD3-FLD5 with words 32-35 set)? false for FLD1, unreadable or missing.
bool FaldPanelFileHasPedColour(const std::wstring& path);
// Cheap header peek: the file's signal transfer (FALD_TRANSFER_PQ / FALD_TRANSFER_GAMMA) without loading the
// tables. false when the file is unreadable or not a FALD panel file (then `transfer` is left untouched).
bool FaldPanelFileTransfer(const std::wstring& path, uint32_t& transfer);
// Cheap header peek: does the file carry a black-frame LED boost LUT (FLD4 / FLD5 with a step count 1..24)?
bool FaldPanelFileHasBoost(const std::wstring& path);
// The GPU looks the boost up by the integer zone COUNT (no float division on the GPU): step i applies from the first
// count N with N / zonesTotal >= lo (DLC FaldModel.boost_of_fraction; the tolerance absorbs the float32 rounding of
// the file's lo so a step edge that is an exact zone count stays on its side). DLC twin: panelfile.boost_zone_threshold.
unsigned int FaldBoostZoneThreshold(float lo, unsigned int zonesTotal);
// CPU reference of the shader's lookup: the boost of a frame with `activeZones` non-black zones (1.0 without a LUT).
float FaldBoostOfCount(const FaldPanelParams& p, unsigned int activeZones);
// CPU reference of the statistic pass's zone flag (HLSL g_faldStatSource, DLC FaldModel.active_zones / gpuemu
// Emu.stat_active): `maxChannelNits` = the brightest channel (as-if-white nits) of each of the zone's `n` pixels.
// LIT || (boostRule MEAN ? mean(nits^gamma) >= thresh : DIM). Sequential float sums — the GPU's reduction order differs
// in the last bits only. false for n = 0.
bool FaldBoostZoneActive(const FaldPanelParams& p, const float* maxChannelNits, size_t n);
// The conv pass's kernel-table layout for S sub-offsets per thread (shared/fald_shader.h g_faldConvSource, FALD_CONV_SO):
// the file's [sub * sub][Ht][Wt] table (slice so = (fy % sub) * sub + fx % sub) re-laid out as [g][jj]{header}[ii][s],
// so = g * S + s: each (g, jj) row = one float4 header (lo, hi as int bits: the first and last tap column ii at which any
// of the row's S slices is non-zero; lo = 1, hi = 0 for an all-zero row) + the taps padded to a multiple of 4 floats, i.e.
// FaldConvRowStride(Wt, S) floats per row; the slices of the last group beyond sub * sub are zero. The pass sums only
// lo .. hi: exact for a table with no negative tap (a +0 term leaves a non-negative float32 sum bit for bit) — a table
// with a negative or -0 tap gets full rows (lo = 0, hi = Wt - 1). The result's size is a multiple of 4 floats.
unsigned int FaldConvRowStride(unsigned int Wt, unsigned int S);
unsigned int FaldConvGroups(unsigned int sub, unsigned int S);
std::vector<float> FaldConvTableLayout(const std::vector<float>& table, unsigned int sub, unsigned int Wt, unsigned int Ht, unsigned int S);
// Which variant (0..3 <-> S = 1, 2, 4, 8) a host runs for this lattice: g_faldConvVariantOverride when >= 0 (tests, the
// HW harness), else the policy below. Both hosts call it at build, so they always agree.
unsigned int FaldConvVariant(unsigned int cols, unsigned int rows, unsigned int sub);
extern int g_faldConvVariantOverride;   // -1 = the policy; set before a build (not thread-safe by design: tests only)
// Passes 2b + 2c fused into one dispatch (shared/fald_shader.h g_faldGainBlurSource) or the three passes + copy: -1 = by
// the file's sigma (FaldGainBlurFused), 0 = the three passes, 1 = fused when the sigma allows it. Tests only, as above.
extern int g_faldGainFusedOverride;
// The change-driven path (shared/fald_change.h): -1 = by the rules, 0 = never (every run full). Tests only, as above.
extern int g_faldPartialOverride;
// Does a file with this transfer belong to this monitor mode? (PQ <-> HDR, gamma <-> SDR/ACM.)
bool FaldTransferMatchesMode(uint32_t transfer, bool monitorHdr);
// The panel lattice (origin + latW x latH) must lie inside the monitor's frame.
bool FaldLatticeFits(const FaldPanelParams& p, int width, int height);
// CPU reference of the shaders' zone mapping (HLSL ZoneEdgeX / ZoneEdgeY / ZoneOfPixel; docs/fald-fractional-pitch.md),
// one axis: `count` zones over `extent` px. FaldZoneEdge = the lattice-local first pixel of zone `index` (0 .. count;
// edge(count) = extent): index * extent / count rounded to the nearest pixel edge, ties to the lower one.
// FaldZoneOfPixel = the zone whose span holds lattice-local pixel `local` (< extent): the zone its centre lies in. Exact
// integer math; an integer pitch P gives index * P and local / P. count >= 1, extent <= FALD_LATTICE_MAX_PX.
uint32_t FaldZoneEdge(uint32_t index, uint32_t count, uint32_t extent);
uint32_t FaldZoneOfPixel(uint32_t local, uint32_t count, uint32_t extent);
// Does the lattice have a fractional pitch on either axis (latW % cols or latH % rows non-zero)?
bool FaldLatticeFractional(const FaldPanelParams& p);
// Size + last-write stamp of the params file (false when it cannot be read). Both paths rebuild on a change.
bool FaldPanelFileStamp(const std::wstring& path, unsigned long long& size, unsigned long long& mtime);

// ---------------------------------------------------------------------------------------------------------------------
// Starfield balancing's settings, clamped ONE way for both paths (src/fald.cpp FaldStarfieldClamp on the overlay's
// settings, dwm_hook/hook_fald.cpp SanitizeTuning on the tuning tail the hook reads): every field into its documented
// range (DLC StarfieldParams; the mock's validation uses the same limits), NaN -> the default, the smoothstep pairs kept
// ordered (hi >= lo, also when hi was NaN), the reaches bounded (they size shader loops). Any value already in range is
// returned unchanged, so valid settings give the same CB words as before on either path.
// ---------------------------------------------------------------------------------------------------------------------
constexpr unsigned int FALD_STAR_EVEN_REACH_MAX = 12;
constexpr unsigned int FALD_STAR_REACH_MAX = 4;
inline void FaldSanitizeStarfieldFields(float& even, float& targetGain, float& targetSigma,
                                        float& keepNits, float& capNits, float& strength,
                                        float& areaLo, float& areaHi, float& peakHi,
                                        float& nbLo, float& nbHi,
                                        unsigned int& reach, unsigned int& evenReach) {
    auto clampF = [](float v, float lo, float hi, float dflt) { return (v != v) ? dflt : (v < lo ? lo : (v > hi ? hi : v)); };
    even = clampF(even, 0.0f, 1.0f, 0.8f);
    targetGain = clampF(targetGain, 0.05f, 2.0f, 1.0f);
    targetSigma = clampF(targetSigma, 0.0f, 4.0f, 0.0f);
    keepNits = clampF(keepNits, 0.0f, 10000.0f, 100.0f);
    if (evenReach > FALD_STAR_EVEN_REACH_MAX) evenReach = FALD_STAR_EVEN_REACH_MAX;
    capNits = clampF(capNits, 0.0f, 10000.0f, 0.0f);
    strength = clampF(strength, 0.0f, 1.0f, 1.0f);
    areaLo = clampF(areaLo, 0.0f, 1.0e6f, 40.0f);
    areaHi = clampF(areaHi, 0.0f, 1.0e6f, 160.0f);
    if (areaHi < areaLo) areaHi = areaLo;
    peakHi = clampF(peakHi, 0.0f, 10000.0f, 0.0f);
    if (reach > FALD_STAR_REACH_MAX) reach = FALD_STAR_REACH_MAX;
    nbLo = clampF(nbLo, 0.0f, 1.0f, 0.15f);
    nbHi = clampF(nbHi, 0.0f, 1.0f, 0.30f);
    if (nbHi < nbLo) nbHi = nbLo;
}
