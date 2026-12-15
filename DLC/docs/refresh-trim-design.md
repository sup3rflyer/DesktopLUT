# Per-refresh-rate trim — design study (2026-10-16, offline)

The owner's plan (2026-10-16): calibrate at 60 Hz, take simple readings at the other refresh rates, and adjust the 60 Hz
calibration if the difference is predictable.

## 1. What the PA32UCXR does at 47.952 Hz (HDR, full stack, desktop gamma off)

Runs in `runs/probes/` (i1D3, full field):
- `20261016_182033_…mpvref_dgoff` = 60 Hz (A)
- `20261016_191122_…_48hz`
- `20261016_191548_…_60hz_b` = 60 Hz (B), 5 min after the 48 Hz run

Compared against B, the nearest run in time:

| patch (code) | Y at 60 Hz | 48 / 60 | Δ PQ code | Δx | Δy |
|---|---|---|---|---|---|
| grey 120 | 0.502 | 1.0448 | +1.9 | +0.0002 | −0.0003 |
| grey 193 | 1.995 | 1.0430 | +2.6 | +0.0002 | −0.0003 |
| grey 307 | 9.88 | 1.0401 | +3.2 | +0.0002 | −0.0002 |
| grey 451 | 49.4 | 1.0347 | +3.3 | +0.0002 | +0.0001 |
| grey 520 | 98.8 | 1.0301 | +3.1 | +0.0003 | +0.0002 |
| grey 594 | 200.6 | 1.0251 | +2.7 | +0.0004 | +0.0002 |
| grey 693 | 501 | 1.0180 | +2.0 | +0.0005 | +0.0002 |
| grey 770 | 1001 | 1.0119 | +1.3 | +0.0004 | +0.0002 |
| red / green / blue 520 | 27.4 / 67.6 / 6.17 | 1.030 / 1.027 / 1.028 | | | |
| C / M / Y 520 | | 1.027 / 1.030 / 1.028 | | | |

- **Luminance only.** Chromaticity is unchanged within 0.0005. All primaries and secondaries at code 520 rise by the same 2.7–3.0 % as grey 520 (+3.0 %). The effect depends on the signal level, not on the channel.
- **Smooth in log level.** ln(ratio) falls about 0.0045 per decade from 0.5 to 10 nits, and about 0.0137 per decade from 10 to 1000 nits. Extrapolated, it is about +0.8 % at 1800 nits.
- **Drift is the same order as the effect, so brackets are mandatory.** The two 60 Hz runs, 55 min apart, differ by −0.3…−0.5 % on greys and by +1.3 % (red) / −1.0 % (green) per channel. That drift produced the earlier "+0.0012 x at 48 Hz", which disappears against the nearest 60 Hz run.
- Probable cause: LC settling or drive timing scales with frame time; a longer frame lets more light through. That is an inference, not a measurement. It matters for whether other refresh rates are predictable (§3).

## 2. What correcting it takes

The effect is one curve applied equally to R, G and B: a gain g_R(Y) = 1 / ratio_R(Y) on linear light, which is −1.3 to −3.3 PQ codes here.

- In DesktopLUT terms it is a **per-refresh grey-curve trim in the MHC 1D LUT, with the matrix untouched**. The MHC stays the sole owner of the neutral axis.
- Below the lowest measured level, hold the trim flat (0.5 nit is +4.5 %, and the near-black ratio cannot be measured reliably).
- Above the top measured level, extend it in log level up to the panel peak.

**DesktopLUT side.** These are options, and the choice is the owner's:
- **(a) Refresh-keyed MHC variant.** On a refresh change (WM_DISPLAYCHANGE), swap to a profile baked with that rate's trim, through the same machinery as the permutation cache: files only, associated once at swap time, swaps serialised (`SwapMhcPermBits`). The trim must not be a new perm bit: it is a value per rate, not a flag. Treat it like DG's SDR-white stamp instead: the variant is keyed and stamped by its rate, and regenerated when the stamp is off.
  - Risk: the mpv refresh script switches on fullscreen, and a profile swap per switch is one more association event. That is the source of the MHC silent-drop bug, so the transition burst must cover it.
- **(b) Hook/overlay shader trim.** A per-monitor gain curve in the DWM hook (shared config), keyed by the live refresh rate. It needs no profile swap, but it puts a neutral-axis correction outside the MHC, which breaks the MHC-owns-neutral rule. Not recommended.

Recommendation: (a). The trim is the size of a calibration residual (≤ 4.5 %), so a stale or failed swap degrades gracefully to today's behaviour.

## 3. The readings the owner proposed (next HW sitting, ~20 min, the owner switches the rate)

Per rate, in the order 60 → R → 60 (a time bracket; the drift above makes it mandatory):
- 8 greys: 0.5, 2, 10, 50, 100, 200, 500, 1000 nits;
- one primary set at code 520 as the channel-independence check.

That is about 3 min per leg and about 9 min per rate with the bracket. With R ∈ {47.952, 50, 59.94}, plus 23.976 if the panel accepts it, the sitting takes about 30 min. 59.94 vs 60 is a control and should come out ≈ 1.000.

**Predictability test.**
- Fit ln(ratio) as a function of level × frame period. If it scales linearly with the frame period (20.85 / 20 / 16.68 ms), the trims for unmeasured rates can be interpolated. The 50 Hz point decides this; 48 and 60 Hz alone cannot.
- If it doesn't scale linearly, measure each rate actually used (the owner uses 47.952 and 60; 50 only for PAL content).

**DLC side** (after the sitting): a small `refresh-trim` flow.
- It reads the bracketed greys, fits the smooth curve, and writes the per-rate trim into the profile or DesktopLUT state.
- Every run is LLM-overseen, like the rest of DLC. The flow has no autonomous mode.
- The refresh switch itself is a display mode change, so the flow asks the user each time.

## 4. Open questions for the owner

1. (a) refresh-keyed MHC variants, as recommended, or something else?
2. Which rates to support: just the ones in use (47.952, 60), or a general grid?
3. Should DLC switch the refresh rate itself during the trim flow (a display-mode change, with consent), or should the user switch it while DLC waits?
