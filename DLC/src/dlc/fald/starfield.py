"""Starfield balancing — EXPERIMENT (work guide ticket S1, owner 2026-09-18): EVEN OUT the backlight over a field of
scattered tiny highlights. It changes the content on purpose; the question is how imperceptible it can be made.

Why (HW 2026-09-18, work guide "HW 2026-09-18" item 2h). On a mini-LED panel a sparse sub-zone highlight is shown with
the LCD wide open, so its luminance AND the haze around it are both set by the LED drive of its zone — and that drive
follows the highlight's REQUESTED level (~request^0.55 — camera 2026-09-20, the stars' own flux at 3-8 px,
results/phone_camera_2026-09-20/stars/stars_summary.json; the 2026-09-18 meter haze fit gave 0.6), hardly its size:
one white pixel drives its zone to ~12 %. (Camera refinement: the star's OWN displayed level does grow with its size —
7 -> 26 nit per px from 1 to 8 px at 1842 requested — while the HAZE is flat from 1 to 4 px and rises only at 8 px.)
Real content rarely sits on a code-0 black, so the zones of such a field are lit anyway; what shows is the UNEVENNESS —
the zone holding a brighter speck drives harder than its neighbours, a zone-shaped patch of haze that comes and goes
as the specks move. Pixel-side compensation cannot remove it near black (nothing can go below the pedestal). The one
lever is the requested level of the specks themselves: equal peaks -> equal drives -> an even veil instead of patches.

This module is the REFERENCE (numpy, the model's scale-5 raster, as-if-white nits). Twins that must stay in lockstep:
``dlc/fald/gpuemu.py`` (GPU order, full resolution), ``shared/fald_shader.h`` (passes S0 / S1 / S2 + ``Balance``; the fused
star graph S0F / S3 runs the same rules) and ``shared/fald_starfield.h`` (the AUTO resolver); ``tests/test_fald_starfield*.py``
and ``tests/test_fald_transfer.py`` pin the numbers and the shared constants.

THE RULES (v2, "Light & Elastic" step 2, 2026-12; v1 2026-09-19 had a zone's darkest pixel as its background, no probe and a
yes / no speck flag). s = a pixel's brightest channel clipped to white; ss = smoothstep with a floored denominator; box(r) =
the (2r+1)^2 zone neighbourhood, zero outside the lattice; d = chebyshev zone distance; span = ``star_span(area_hi)`` px = the
side of the square whose area is area_hi (4 .. 31; 12 at the v1 area_hi 160): the rule's one length scale.

Per zone, in this order
   1. floored statistic (the layer's own): ``peak`` = max s, ``total`` = sum s over pixels ABOVE the drive floor;
      ``has`` = peak > 0 (the brightest pixel is lit); ``drive`` = DriveOf(min(peak, total / A0)), or the layer's context
      statistic where the panel file carries one (``FaldParams.stat_kind`` "ctxpow", FLD5).
   2. un-gated statistic over ALL pixels (real content never sits on code 0: a lit sky must not count as lit area):
      ``peak_all`` = max s, ``sum_all``, ``n`` = pixel count (px^2), and ``arg`` = the zone-local position (lx, ly) of the
      brightest pixel (ties: the one nearest the zone border — largest max(|2 lx - (cw - 1)| ch, |2 ly - (ch - 1)| cw) —
      then the first in row-major order).  ``b`` = the zone's BACKGROUND = max(min s, 0.75 max(gm - 4 eps, 0)), gm = the
      geometric mean of max(s, eps), eps = the context statistic's floor (0.05 nits without one, never below 1e-6): one
      dead pixel or a dark text stroke no longer makes a lit sky count as lit area, while a black zone stays at 0 (a few
      lit pixels on black lift gm by less than the 4 eps).
   3. ``speck`` = peak_all - b > max(FLAT_ABS, FLAT_REL * peak_all)  (a flat zone has no speck; the quotient below is
      never formed for it);  ``a_eff`` = (sum_all - b n) / (peak_all - b) = px^2 at the peak level ABOVE the background
      inside the zone (0 when not speck).
      THE PROBE (zones with has, speck and a_eff < area_hi; every other zone is out on area alone): from ``arg`` walk +x, -x,
      +y, -y up to 2 span px each, across zone borders, inside the lattice; a run ends at the first pixel below b + 0.5
      (peak_all - b).  h = 1 + the two horizontal runs, v = 1 + the two vertical ones, mx = the largest pixel met;
      own = 1 - ss(PROBE_F0, PROBE_F1, mx / peak_all) — the run is this zone's feature unless it leads to something brighter
      (the glow of a neighbour's star); line = own ss(span, 2 span, max(h, v)) — a run much longer than a star is a UI line,
      a window border, a text rule; ``area`` = max(a_eff, own (pi / 4) h v) — the feature's true size where a zone border
      cuts it.
   4. ``sparse`` = (1 - ss(area_lo, area_hi, area)) (1 - line), x (1 - ss(peak_hi, 2 peak_hi, peak)) when peak_hi > 0; 0
      unless has and speck.  ``solid`` = (1 - sparse) * drive * has  (the zone as ordinary content; a star-free zone of a lit
      sky is "solid" at its dim drive — 0.03 .. 0.11 for 1 .. 20 nits on the PA32UCXR fit, below nb_lo).
   5. ``gate`` G = clamp(GATE_INV sparse, 0, 1) — how much of a SPECK ZONE this is: 1 from sparse 0.1 up, falling to 0 with
      it, so a star growing out of the size range lets go without a step.  (``spk`` = G > 0, for evidence.)
   6. ``near`` = max over zones z' at chebyshev distance d <= reach + 1 of solid(z') * k(d), k(d) = clamp((reach + 1 -
      d) / 2, 0, 1): a TAPERED protection field (reach 2: d <= 1 -> 1, d = 2 -> 0.5, d = 3 -> 0; reach 0: only the zone
      itself, at 0.5). Next to real content the backlight is set by that content; evening a speck there buys nothing.
   7. ``w0`` = sparse * strength;  ``w`` = w0 * (1 - ss(nb_lo, nb_hi, near)).  ``flank``: the zone's brightest pixel
      lies within FLANK_PX (2) px of the edge / corner it shares with a neighbour z', z' has a LARGER peak, and z''s
      brightest pixel lies within span px of that same edge (and, along the edge, within span px of this zone's) — the two
      maxima are ONE feature straddling the border: the spill of a bright star is not an independent dim star.  ``wt`` = the
      zone's weight in the target average: 0 for a flank zone; w / (1 + n) when n neighbours fulfil the same geometry with
      an EQUAL peak (a flat-topped feature straddling the border: its zones share one vote); else w. (A flank zone keeps w /
      w0: its pixels are still acted on, with the shared target.)
   8. ``target`` = max(exp(mean + target_sigma * std) * target_gain, keep_nits), min cap_nits when > 0, min white
      (keep_nits = an ABSOLUTE floor: hardware says a field of 100-nit specks makes 0.02-0.03 nits of haze — nothing to
      fix below ~100 nits, so a field whose every peak is below keep_nits is left bit-identical);  mean = S(wt ln
      peak) / S(wt), std = sqrt(S(wt (ln peak - mean)^2) / S(wt)) — the weighted mean and SPREAD of ln peak;  S = the
      TAPERED sum over box(even_reach) with zone weight (E + 1 - d) / (E + 1) (a star entering or leaving the window
      changes the target continuously); the zone's own peak where S(wt) = 0. A real star field is a heavy-tailed
      population of faint specks (a film frame: median 2 nits, p99 74, max 175): its bare geometric mean would flatten
      the stars that matter — keep_nits is what spares it (default); target_sigma > 0 is the tunable alternative: mean +
      1 std leaves the body of the field alone and COMPRESSES the outliers above it (even < 1 keeps their order). (The variance is summed about the mean, not as S(wt ln^2) / S - mean^2:
      in float32 the latter loses a uniform field's exact 0.)
   9. the fields the pixels read:
        ``w0_field`` = lerp(carry, w0, G), w0 itself at G = 1.  carry = the G-weighted mean w0 of the 3x3 neighbourhood,
                       S3(w0) / max(S3(G), 1), x (1 - ss(nb_lo, nb_hi, its own solid)) — so a speck near the border of a
                       zone WITHOUT one (empty, star-free (grainy) sky, a non-star shape) keeps its weight (the carry only
                       serves the neighbours' border pixels: see the own-zone gate), a window / UI zone carries 0;
        ``ln_t`` = ln target (ln white where the target is 0);  ``ln_pk`` = lerp(ln_t, ln peak, G), ln peak itself at G = 1;
        ``ln_b`` = ln max(b, 1e-12);
        ``near`` (item 6);  ``gate`` (item 5).

Per pixel, m = its brightest channel. Bilinear between zone CENTRES, clamped (the border zones' values are held outside
the outermost centres): w0_field, ln_t, ln_pk, ln_b, near. NEAREST (the pixel's own zone): gate G.
      w_px     = G * w0_px * (1 - ss(nb_lo, nb_hi, near_px))  protection interpolated on its own: a star drifting
                                                              away from solid content gains weight continuously
      pull     : g = ss(GATE_LO, GATE_HI, t_px / b_px);  T_floor = b_px + SPECK_LO * max(pk_px - b_px, 0);
                 T' = exp(lerp(ln max(t_px, T_floor), ln t_px, g))   the pull threshold: the target while it is well
                 above the background (the whole profile of a soft star comes down together), rising to the bottom
                 of the speck band as the target nears / undercuts the background (the sky is never reached)
      m > T'   : mc = min(m, white)  (the level the panel SHOWS: a 10 000-nit PQ request and a panel-white one balance alike)
                 out = max( exp(ln mc + w_px * even * (ln T' - ln mc)),  min(b_px, m) )   MONOTONE in m (no gate inside
                 the exponent: out(T') = T', slope 1 - w_px even >= 0 above it, flat above white)
                 acts when out < m * (1 - PULL_EPS)   (the floor is exp(ln b): equal to b only to rounding)
      m <= T'  : untouched (nothing is ever brightened)
      a pixel is acted on only when w_px > 0 and m > 0 — so only where its OWN zone's gate G > 0 (own-zone gate: a
      non-star shape in a carrying zone is never touched); then all three channels x out / m (hue-preserving). Every other
      pixel is returned BIT-identical (scale exactly 1).
Consequences: a field whose peaks all lie below keep_nits is bit-identical; with the target below / near the sky a star
stops at the bottom of its speck band b + 0.25 (pk - b) — cap_nits below that level is not reached, by design (the sky
is never dug into); T' then follows the INTERPOLATED zone peak and may tilt by ~10 % across a wide star.
Why there is no lift (retired 2026-10-26): lifting specks below the target toward it raised the very haze the pull evens
(at lift 1 the veil was 4-20 % more even while lifted stars were multiplied x8-x50, p90 x55-x155;
results/fald_inside_2026-09-18/clip_tools/lift_sweep.py), and a 1-px UI line across a zone passed the speck-area test, so
SDR desktops grew bright, zone-graded lines (v1 also PULLED such lines down, to x0.28-0.32; the probe's line term ended
that). The glow fill took over the evenness job.
Why target_sigma defaults to 0 (owner's real clips, 2026-09-19, star-zone LED drive change as the haze proxy): with mean +
1 std / even 0.6 the FALD stress clips lose the win the owner liked (Christmas lights -4 / -0.1 / -1 %, Chroma Galaxies
-6 / -0.1 %: their specks mostly sit AT the clip level, so mean + sigma lands near the top), while the geometric mean at
even 0.8 keeps it (-42 / -36 / -18 % and -39 / -13 %). keep_nits 100 is what protects a dim star field — Gravity is left
alone with it (-0.4 %, 4 stars touched, 175 -> 165 nits) — so the spread term is a tunable, not a default.

Parameters (``StarfieldParams`` defaults = C++ ``FaldStarfieldSettings`` = the mock's): even 0.8, target_gain 1,
target_sigma 0, keep_nits 100, even_reach 8, cap_nits 0, area_lo 40, area_hi 160, peak_hi 0, reach 2, nb_lo 0.15, nb_hi 0.30,
strength 1.  STAR TUNING: AUTO (the host's default) takes keep_nits, even_reach, area_lo, area_hi and reach from the panel
file instead: :func:`resolve_auto`, bit for bit ``FaldStarfieldResolve``.
Constants: speck band floor SPECK_LO 0.25, FLAT_ABS 1e-6, FLAT_REL 0.02, GATE_LO / GATE_HI 1 / 2, PULL_EPS 1e-5, FLANK_PX 2,
PROBE_F0 / PROBE_F1 1.25 / 2, GATE_INV 10, floors 1e-12.
"""
from __future__ import annotations

import math
from dataclasses import dataclass, replace

import numpy as np

from .model import FaldModel


@dataclass(frozen=True)
class StarfieldParams:
    even: float = 0.8                # how far a peak above the local target is pulled onto it in the log domain (0 = off,
                                     # 1 = equalised; < 1 COMPRESSES and keeps the order of the stars)
    target_gain: float = 1.0         # the target relative to exp(mean + target_sigma std) (< 1 = a calmer field)
    target_sigma: float = 0.0        # the target sits this many standard deviations of ln peak above the local mean
                                     # (0 = the geometric mean, the default; a tunable, range 0..4 — see "Why" above)
    keep_nits: float = 100.0         # the target never falls below this (as-if-white nits; 0 = no floor): specks up to
                                     # ~100 nits make no visible haze (HW: 0.02-0.03 nits for a 100-nit speck in EVERY zone)
    even_reach: int = 8              # zones (each side) the local target looks at, tapered (offline, even 1 / sigma 0: 3
                                     # leaves the target noisy at ~10 % star occupancy; 8 cut the predicted veil spread
                                     # 25 % cap-only, 38 % with the since-retired lift)
    cap_nits: float = 0.0            # absolute ceiling of the target (as-if-white nits); 0 = none
    area_lo: float = 40.0            # px² effective lit area above the background: fully star-like at / below this ...
    area_hi: float = 160.0           # ... not at all at / above this (a 12x12-px highlight); its side = the length scale span
    peak_hi: float = 0.0             # > 0: zones whose peak exceeds this are left alone (gone by 2x); 0 = no limit
    reach: int = 2                   # zones (each side) of full protection around solid content; the taper adds one more
    nb_lo: float = 0.15              # solid drive (tapered field / a carrying zone's own): full effect at / below this
    nb_hi: float = 0.30              # (the dim floor of a non-black field is ~0.1) ... none at / above this
    strength: float = 1.0            # overall blend 0..1 (the live knob)


FLAT_ABS = 1e-6               # a zone whose peak is not more than max(FLAT_ABS, FLAT_REL * peak) above its background is
FLAT_REL = 0.02               # flat: no speck (HLSL FALD_STAR_FLAT_ABS / _REL, gpuemu STAR_FLAT_ABS / _REL)
SPECK_LO = 0.25   # the bottom of a speck: this far from the background toward the zone peak (FALD_STAR_SPECK_LO)
FLANK_PX = 2                  # a zone's brightest pixel this close to a shared edge ... (HLSL FALD_STAR_FLANK_PX)
                              # ... with the brighter neighbour's maximum within star_span behind it = one straddling feature
GATE_LO, GATE_HI = 1.0, 2.0   # pull threshold over target / background: the bottom of the speck band at / below LO, the
                              # target itself from HI on (HLSL FALD_STAR_GATE_LO / _HI, gpuemu STAR_GATE_LO / _HI)
PULL_EPS = 1e-5               # a pull ending within this (relative) of the pixel itself is no pull (FALD_STAR_PULL_EPS)
PROBE_F0, PROBE_F1 = 1.25, 2.0   # the probe's run leads to something brighter by this factor: own feature at / below F0,
                              # another zone's from F1 on (HLSL FALD_STAR_PROBE_F0 / _F1)
GATE_INV = 10.0               # G = clamp(GATE_INV * sparse): full from sparse 0.1 (HLSL FALD_STAR_GATE_INV)
BG_EPS_DEFAULT = 0.05         # the background's log floor (nits) without a context statistic: FaldPanelParams::ctxEps's default
PI_4 = 0.78539816             # the area of an h x v ellipse over h v, as the HLSL spells it (float32 of pi / 4)
EVEN_REACH_MAX, REACH_MAX = 12, 4   # FALD_STAR_EVEN_REACH_MAX / FALD_STAR_REACH_MAX (shared/fald_starfield.h)


def star_span(area_hi: float) -> int:
    """C++ ``FaldStarSpan`` (CB word 87): the side in px of the square whose area is ``area_hi``, 4 .. 31. (The C++ takes a
    float: so does this. A NaN reads 4; clamped before the floor, so an infinite area is 31.)"""
    a = float(np.float32(area_hi))
    return int(math.floor(min(max(math.sqrt(a if a > 0.0 else 0.0), 4.0), 31.0)))


# ---- the AUTO resolver (shared/fald_starfield.h)
@dataclass(frozen=True)
class StarfieldAutoResolved:
    """C++ ``FaldStarResolved``: the five settings AUTO governs + the span derived from area_hi. The defaults are the v1
    constants, which the PA32UCXR's own files resolve to."""
    area_lo: float = 40.0
    area_hi: float = 160.0
    reach: int = 2
    even_reach: int = 8
    keep_nits: float = 100.0
    span: int = 12

    def apply(self, sp: StarfieldParams) -> StarfieldParams:
        """``sp`` with the five governed settings replaced by these."""
        return replace(sp, area_lo=self.area_lo, area_hi=self.area_hi, reach=self.reach, even_reach=self.even_reach,
                       keep_nits=self.keep_nits)


def half_ring(k_true) -> int:
    """C++ ``FaldStarHalfRing``: the smallest Chebyshev ring (in zones) holding at least 48 % of the real spread kernel's
    light, summed over every sub-offset. ``k_true`` = (sub, sub, 2 rT + 1, 2 cT + 1), (N, 2 rT + 1, 2 cT + 1) or one
    (2 rT + 1, 2 cT + 1) slice. 2 — the v1 reach — for a missing or empty (all-zero) table."""
    if k_true is None:
        return 2
    k = np.asarray(k_true, dtype=np.float32).astype(np.float64)        # the file's floats, summed in double
    if k.size == 0:
        return 2
    if k.ndim < 2 or k.shape[-1] % 2 == 0 or k.shape[-2] % 2 == 0:
        raise ValueError(f"k_true must end in two odd dimensions (2 rT + 1, 2 cT + 1), got {k.shape}")
    r_r, r_c = k.shape[-2] // 2, k.shape[-1] // 2
    if max(r_r, r_c) >= 128:
        return 2
    idx = np.maximum(np.abs(np.arange(k.shape[-2]) - r_r)[:, None], np.abs(np.arange(k.shape[-1]) - r_c)[None, :])
    k = k.reshape(-1, *idx.shape)
    # bincount adds in element order (slice, row, column): the C++ loop's order, so the same doubles
    ring = np.bincount(np.broadcast_to(idx, k.shape).ravel(), weights=k.ravel(), minlength=max(r_r, r_c) + 1)
    total = 0.0
    for v in ring:
        total += float(v)
    if not total > 0.0:
        return 2
    cum = 0.0
    for r, v in enumerate(ring):
        cum += float(v)
        if cum >= 0.48 * total:
            return r
    return len(ring) - 1


def half_ring_from_model(model: FaldModel) -> int:
    """:func:`half_ring` of the kTrue table this model exports (``export.kernel_tables``: the panel file's floats)."""
    from .export import kernel_tables
    return half_ring(kernel_tables(model)[0])


def resolve_auto(cols, rows, lat_w, lat_h, area0, tmin, white, half_ring_val) -> StarfieldAutoResolved:
    """C++ ``FaldStarfieldResolve``, operation for operation in double: the panel's own values of the governed settings from
    its panel file — the lattice (zones; extent in px), A0 (px^2), the leak fraction tmin, white (nits) and the spread's
    half-light ring (:func:`half_ring`). The floats go through float32 first, as the file stores them. A missing / invalid
    fact (a zero count or extent, white or A0 not > 0) gives the v1 numbers."""
    cols, rows, lat_w, lat_h, ring = (int(x) for x in (cols, rows, lat_w, lat_h, half_ring_val))
    area0, tmin, white = (float(np.float32(x)) for x in (area0, tmin, white))
    if cols <= 0 or rows <= 0 or lat_w <= 0 or lat_h <= 0 or not white > 0.0 or not area0 > 0.0:
        return StarfieldAutoResolved()
    r5 = lambda v: float(np.floor(v + 0.5))
    zones = float(cols) * float(rows)
    cell = (float(lat_w) * float(lat_h)) / zones
    hi = 160.0 * math.sqrt(cell / 3600.0)
    hi = min(max(hi, 32.0), 1024.0, 0.35 * cell, 0.40 * area0)
    hi = max(r5(hi), 12.0)
    lo = max(r5(hi / 4.0), 8.0)
    even = min(max(r5((math.sqrt(zones / 8.0) - 1.0) / 2.0), 2.0), float(EVEN_REACH_MAX))
    haze = max(tmin, 0.0) * white
    cap = 0.82 * white
    if haze <= 0.0:
        keep = cap
    elif haze < 0.326 * 1e6:
        keep = min(white * math.pow(0.326 / haze, 1.0 / 0.6), cap)
    else:
        keep = 0.0
    keep = min(max(keep, 100.0), cap)
    keep = 5.0 * r5(keep / 5.0)
    return StarfieldAutoResolved(area_lo=float(np.float32(lo)), area_hi=float(np.float32(hi)), reach=min(max(ring, 1), REACH_MAX),
                                 even_reach=int(even), keep_nits=float(np.float32(keep)), span=star_span(hi))


def resolve_auto_for_model(model: FaldModel) -> StarfieldAutoResolved:
    """:func:`resolve_auto` for the panel file this model would export."""
    p = model.p
    k = int(p.scale)
    return resolve_auto(p.cols, p.rows, model.w * k, model.h * k, p.stat_area0_px2, p.tmin, p.white_nits,
                        half_ring_from_model(model))


def resolve_auto_for_panel(panel: dict | None) -> StarfieldAutoResolved:
    """:func:`resolve_auto` for a parsed panel file (``panelfile.read_panel_file``); None = no usable file: the v1 numbers."""
    if not panel:
        return StarfieldAutoResolved()
    return resolve_auto(panel["cols"], panel["rows"], panel["latW"], panel["latH"], panel["area0"], panel["tmin"],
                        panel["white"], half_ring(panel.get("kTrue")))


def is_v1_defaults(keep_nits, even_reach, area_lo, area_hi, reach) -> bool:
    """C++ ``FaldStarIsV1Defaults``: the five governed settings were never touched."""
    near = lambda v, d: abs(float(np.float32(np.float32(v) - np.float32(d)))) <= float(np.float32(1e-3))
    return (near(keep_nits, 100.0) and int(even_reach) == 8 and near(area_lo, 40.0) and near(area_hi, 160.0)
            and int(reach) == 2)


def _smoothstep(lo: float, hi: float, x: np.ndarray) -> np.ndarray:
    t = np.clip((x - lo) / max(hi - lo, 1e-12), 0.0, 1.0)
    return t * t * (3.0 - 2.0 * t)


def _box(a: np.ndarray, r: int, fn) -> np.ndarray:
    """``fn`` (np.max / np.sum) over the (2r+1)² zone neighbourhood, zero-padded."""
    if r <= 0:
        return a.copy()
    rows, cols = a.shape
    pad = np.pad(a, r, mode="constant")
    return fn([pad[r + dy: r + dy + rows, r + dx: r + dx + cols] for dy in range(-r, r + 1) for dx in range(-r, r + 1)], axis=0)


def near_tapered(solid: np.ndarray, reach: int) -> np.ndarray:
    """The tapered protection field: max over chebyshev distance d <= reach + 1 of solid x clamp((reach + 1 - d) / 2, 0, 1).
    (k falls with d, so the ring maximum equals the running maximum of k(d) x box-max(d).)"""
    out = np.zeros_like(solid, dtype=float)
    for d in range(int(reach) + 2):
        k = min(max((int(reach) + 1 - d) / 2.0, 0.0), 1.0)
        if k > 0.0:
            out = np.maximum(out, k * _box(solid, d, np.max))
    return out


def box_tapered_sum(a: np.ndarray, r: int) -> np.ndarray:
    """Sum over the (2r+1)² zone neighbourhood with weight (r + 1 - d) / (r + 1), d = chebyshev distance; zero-padded."""
    rows, cols = a.shape
    pad = np.pad(a, r, mode="constant")
    out = np.zeros_like(a, dtype=float)
    for dy in range(-r, r + 1):
        for dx in range(-r, r + 1):
            out += pad[r + dy: r + dy + rows, r + dx: r + dx + cols] * ((r + 1 - max(abs(dx), abs(dy))) / (r + 1.0))
    return out


def edge_key(lx: np.ndarray, ly: np.ndarray, cw: int, ch: int) -> np.ndarray:
    """Tie-break of the brightest-pixel position: how near the zone border (larger = nearer), integer."""
    return np.maximum(np.abs(2 * lx - (cw - 1)) * ch, np.abs(2 * ly - (ch - 1)) * cw)


def zone_argmax(model: FaldModel, img: np.ndarray) -> tuple[np.ndarray, np.ndarray]:
    """Zone-local FULL-RESOLUTION position (lx, ly) of each zone's brightest pixel. A raster pixel stands for scale x
    scale equal full-resolution pixels: the rule's tie-break (nearest the zone border, then row-major first) picks one."""
    p = model.p
    k = int(p.scale)
    s = np.minimum(np.max(img, axis=0), p.white_nits)
    blocks = s.reshape(p.rows, model.ch, p.cols, model.cw).transpose(0, 2, 1, 3).reshape(p.rows, p.cols, -1)
    cw, ch = model.cw * k, model.ch * k
    ry, rx = np.divmod(np.arange(model.ch * model.cw), model.cw)
    # the full-resolution pixel of each raster pixel the tie-break would choose (largest key, then row-major first)
    sub_y, sub_x = np.divmod(np.arange(k * k), k)
    fx = rx[:, None] * k + sub_x[None, :]; fy = ry[:, None] * k + sub_y[None, :]
    order_sub = edge_key(fx, fy, cw, ch).astype(np.int64) * (cw * ch) + (cw * ch - 1 - (fy * cw + fx))   # larger = preferred
    best = np.argmax(order_sub, axis=1)
    idx = np.arange(rx.size)
    bx, by, order = fx[idx, best], fy[idx, best], order_sub[idx, best]
    is_max = blocks >= blocks.max(axis=2, keepdims=True)
    pick = np.argmax(np.where(is_max, order[None, None, :], -1), axis=2)
    return bx[pick], by[pick]


def flank_zones(peak: np.ndarray, lx: np.ndarray, ly: np.ndarray, cw: int, ch: int,
                span: int) -> tuple[np.ndarray, np.ndarray]:
    """(flank flag, number of equal-peak partners) of the module docstring's item 7 (cw, ch = the zone size and ``span`` =
    :func:`star_span`, all in full-resolution px)."""
    rows, cols = peak.shape
    flank = np.zeros((rows, cols), dtype=bool)
    equal = np.zeros((rows, cols), dtype=int)
    pad = lambda a, fill: np.pad(a, 1, mode="constant", constant_values=fill)
    pp, px, py = pad(peak, 0.0), pad(lx, 0), pad(ly, 0)
    for dy in (-1, 0, 1):
        for dx in (-1, 0, 1):
            if dx == 0 and dy == 0:
                continue
            npk = pp[1 + dy: 1 + dy + rows, 1 + dx: 1 + dx + cols]
            nx = px[1 + dy: 1 + dy + rows, 1 + dx: 1 + dx + cols]
            ny = py[1 + dy: 1 + dy + rows, 1 + dx: 1 + dx + cols]
            ok = (npk >= peak) & (npk > 0.0)             # the geometry below, for a LARGER (flank) or an EQUAL peak (sharing)
            if dx == 1:
                ok &= (lx >= cw - FLANK_PX) & (nx < span)
            elif dx == -1:
                ok &= (lx < FLANK_PX) & (nx >= cw - span)
            else:
                ok &= np.abs(lx - nx) <= span
            if dy == 1:
                ok &= (ly >= ch - FLANK_PX) & (ny < span)
            elif dy == -1:
                ok &= (ly < FLANK_PX) & (ny >= ch - span)
            else:
                ok &= np.abs(ly - ny) <= span
            flank |= ok & (npk > peak)
            equal += (ok & (npk == peak)).astype(int)
    return flank, equal


def bg_eps(model: FaldModel) -> float:
    """The log floor (nits) of the background's geometric mean = the shader's max(ctxEps, 1e-6): the context statistic's eps
    when the panel file carries one, else the loader's default."""
    p = model.p
    return max(float(p.stat_ctx_eps) if p.stat_kind == "ctxpow" else BG_EPS_DEFAULT, 1e-6)


def zone_levels(model: FaldModel, img: np.ndarray) -> tuple[np.ndarray, np.ndarray, np.ndarray, float]:
    """(peak, background, sum, pixel count) per zone over ALL its pixels — NO drive-floor gate — of the brightest channel
    clipped to white; background = max(darkest pixel, 0.75 max(geometric mean - 4 eps, 0)) (module docstring item 2); sum in
    nits·px² and count in px² of FULL-resolution pixels."""
    p = model.p
    s = np.minimum(np.max(img, axis=0), p.white_nits)
    blocks = s.reshape(p.rows, model.ch, p.cols, model.cw).transpose(0, 2, 1, 3)
    k = float(p.scale ** 2)
    eps = bg_eps(model)
    gm = np.exp(np.log(np.maximum(blocks, eps)).mean(axis=(2, 3)))
    b = np.maximum(blocks.min(axis=(2, 3)), 0.75 * np.maximum(gm - 4.0 * eps, 0.0))
    return blocks.max(axis=(2, 3)), b, blocks.sum(axis=(2, 3)) * k, float(model.ch * model.cw) * k


def probe_runs(model: FaldModel, img: np.ndarray, lx: np.ndarray, ly: np.ndarray, thr: np.ndarray, zones: np.ndarray,
               span: int) -> tuple[np.ndarray, np.ndarray, np.ndarray]:
    """The cross-run probe of the module docstring's item 3 for the ``zones`` (bool mask): (h, v, mx) — the lengths in
    FULL-resolution px of the horizontal and the vertical run through each zone's brightest pixel (zone-local lx, ly) that stay
    at / above ``thr``, each direction at most 2 span px and inside the lattice, and the largest pixel met beside it. 1, 1, 0
    for every other zone."""
    p = model.p
    k = int(p.scale)
    h, v, mx = np.ones(zones.shape), np.ones(zones.shape), np.zeros(zones.shape)
    r, c = np.nonzero(zones)
    n = 2 * int(span)
    if r.size == 0 or n <= 0:
        return h, v, mx
    s = np.minimum(np.max(img, axis=0), p.white_nits)
    ay = r * model.ch * k + ly[r, c]
    ax = c * model.cw * k + lx[r, c]
    steps = np.arange(1, n + 1)
    runs, tops = [], []
    for dy, dx in ((0, 1), (0, -1), (1, 0), (-1, 0)):                  # +x, -x, +y, -y
        fy, fx = ay[:, None] + dy * steps, ax[:, None] + dx * steps
        inside = (fy >= 0) & (fy < model.h * k) & (fx >= 0) & (fx < model.w * k)
        px = np.where(inside, s[np.clip(fy, 0, model.h * k - 1) // k, np.clip(fx, 0, model.w * k - 1) // k], -1.0)
        alive = np.logical_and.accumulate(px >= thr[r, c][:, None], axis=1)
        runs.append(alive.sum(axis=1))
        tops.append(np.where(alive, px, 0.0).max(axis=1))
    h[r, c] = 1.0 + runs[0] + runs[1]
    v[r, c] = 1.0 + runs[2] + runs[3]
    mx[r, c] = np.max(tops, axis=0)
    return h, v, mx


def zone_stats(model: FaldModel, img: np.ndarray) -> tuple[np.ndarray, np.ndarray]:
    """(peak, lit sum) per zone exactly as the layer's statistic pass has them: brightest channel clipped to white,
    pixels above the drive floor only; the sum in nits·px² of FULL-resolution pixels."""
    p = model.p
    s = np.minimum(np.max(img, axis=0), p.white_nits)
    blocks = s.reshape(p.rows, model.ch, p.cols, model.cw).transpose(0, 2, 1, 3)
    lit = blocks > p.drive_floor_nits
    peak = (blocks * lit).max(axis=(2, 3))
    total = (blocks * lit).sum(axis=(2, 3)) * float(p.scale ** 2)
    return peak, total


def zone_plan(model: FaldModel, img: np.ndarray, sp: StarfieldParams) -> dict:
    """The per-zone quantities of the module docstring, items 1-8. Evidence beside the rule's own fields: ``a_eff`` = the lit
    area inside the zone and ``area`` with the probe's, ``line`` = the probe's line term, ``run_h`` / ``run_v`` its runs (px),
    ``spk`` = gate > 0, ``new_peak`` = where the zone's peak lands."""
    p = model.p
    peak, total = zone_stats(model, img)
    peak_all, b, sum_all, n = zone_levels(model, img)
    has = peak > 0.0
    d_span = peak_all - b
    speck = d_span > np.maximum(FLAT_ABS, FLAT_REL * peak_all)
    a_eff = np.where(speck, (sum_all - b * n) / np.maximum(d_span, 1e-12), 0.0)
    lx, ly = zone_argmax(model, img)
    span = star_span(sp.area_hi)
    probed = has & speck & (a_eff < sp.area_hi)
    run_h, run_v, mx = probe_runs(model, img, lx, ly, b + 0.5 * d_span, probed, span)
    own = np.where(probed, 1.0 - _smoothstep(PROBE_F0, PROBE_F1, mx / np.maximum(peak_all, 1e-12)), 0.0)
    line = own * _smoothstep(float(span), 2.0 * span, np.maximum(run_h, run_v))
    area = np.maximum(a_eff, own * PI_4 * run_h * run_v)
    sparse = np.where(has & speck, (1.0 - _smoothstep(sp.area_lo, sp.area_hi, area)) * (1.0 - line), 0.0)
    if sp.peak_hi > 0.0:
        sparse = sparse * (1.0 - _smoothstep(sp.peak_hi, 2.0 * sp.peak_hi, peak))
    gate = np.clip(GATE_INV * sparse, 0.0, 1.0)
    if p.stat_kind == "ctxpow":                         # the P10 context statistic: the layer's own drives (FLD5 S0 `solid`)
        drive = model.cell_drives(img)
    else:
        drive = model.drive_of(np.minimum(peak, total / p.stat_area0_px2))
    solid = (1.0 - sparse) * drive * has
    near = near_tapered(solid, int(sp.reach))
    w0 = sparse * float(np.clip(sp.strength, 0.0, 1.0))
    w = w0 * (1.0 - _smoothstep(sp.nb_lo, sp.nb_hi, near))
    flank, equal = flank_zones(peak, lx, ly, model.cw * int(p.scale), model.ch * int(p.scale), span)
    wt = np.where(flank, 0.0, w / (1.0 + equal))         # a flank zone is no independent star; equal partners share one vote
    lp = np.log(np.maximum(peak, 1e-12))
    wsum = box_tapered_sum(wt, int(sp.even_reach))
    safe_sum = np.where(wsum > 0.0, wsum, 1.0)
    mean = box_tapered_sum(wt * lp, int(sp.even_reach)) / safe_sum
    # S(wt (lp - mean)^2) = S(wt lp^2) - 2 mean S(wt lp) + mean^2 S(wt): exact enough in float64 (the GPU sums the centred form)
    var = np.maximum(box_tapered_sum(wt * lp * lp, int(sp.even_reach)) / safe_sum - mean * mean, 0.0)
    std = np.sqrt(var)
    target = np.exp(mean + float(np.clip(sp.target_sigma, 0.0, 4.0)) * std) * float(sp.target_gain)
    target = np.maximum(target, float(max(sp.keep_nits, 0.0)))     # the absolute floor (before the cap and the white clamp)
    if sp.cap_nits > 0.0:
        target = np.minimum(target, float(sp.cap_nits))
    target = np.minimum(target, p.white_nits)
    target = np.where(wsum > 0.0, target, peak)
    lt = np.log(np.maximum(target, 1e-12))
    pull = np.where(lp > lt, float(np.clip(sp.even, 0.0, 1.0)), 0.0)    # peaks above the target only: nothing is lifted
    new_peak = np.where(has, np.exp(lp + w * pull * (lt - lp)), 0.0)
    return {"peak": peak, "a_eff": a_eff, "area": area, "line": line, "run_h": run_h, "run_v": run_v, "sparse": sparse,
            "gate": gate, "near": near, "w0": w0, "w": w, "target": target, "new_peak": new_peak, "b": b, "solid": solid,
            "spk": gate > 0.0, "flank": flank, "wt": wt, "arg": (lx, ly), "ln_mean": mean, "ln_std": std}


def _bilinear_zones(model: FaldModel, z: np.ndarray) -> np.ndarray:
    """A per-zone field interpolated bilinearly between zone CENTRES on the model's pixel grid (clamped at the border)."""
    p = model.p
    ys = (np.arange(model.h) + 0.5) / model.ch - 0.5
    xs = (np.arange(model.w) + 0.5) / model.cw - 0.5
    y0 = np.clip(np.floor(ys).astype(int), 0, p.rows - 1); y1 = np.clip(y0 + 1, 0, p.rows - 1)
    x0 = np.clip(np.floor(xs).astype(int), 0, p.cols - 1); x1 = np.clip(x0 + 1, 0, p.cols - 1)
    fy = np.where((ys < 0) | (ys > p.rows - 1), 0.0, ys - np.floor(ys))[:, None]
    fx = np.where((xs < 0) | (xs > p.cols - 1), 0.0, xs - np.floor(xs))[None, :]
    top = z[np.ix_(y0, x0)] * (1 - fx) + z[np.ix_(y0, x1)] * fx
    bot = z[np.ix_(y1, x0)] * (1 - fx) + z[np.ix_(y1, x1)] * fx
    return top * (1 - fy) + bot * fy


def _nearest_zones(model: FaldModel, z: np.ndarray) -> np.ndarray:
    """A per-zone field expanded to the pixels of each zone (no interpolation)."""
    return np.repeat(np.repeat(z, model.ch, axis=0), model.cw, axis=1)


def pixel_weight(model: FaldModel, w_zone: np.ndarray) -> np.ndarray:
    return _bilinear_zones(model, w_zone)


def pixel_rule(m, w_px, t_px, b_px, pk_px, even: float, white: float = np.inf) -> dict:
    """The per-pixel formula of the module docstring for brightest-channel levels ``m`` (arrays broadcast): ``out`` =
    the new level, ``acts`` = the pixel is changed at all (without the own-zone gate), + the intermediate quantities.
    out(m) is NON-DECREASING in m for fixed fields: m up to the pull threshold T', m^(1 - a) T'^a above it; never above m."""
    m = np.asarray(m, dtype=float)
    safe = np.maximum(m, 1e-12)
    span_px = pk_px - b_px
    # the pull threshold T': the target while it is well above the background, the bottom of the speck band as it nears /
    # undercuts it — the sky is never reached
    gate = _smoothstep(GATE_LO, GATE_HI, t_px / b_px)
    t_floor = b_px + SPECK_LO * np.maximum(span_px, 0.0)
    ln_floor = np.log(np.maximum(t_px, t_floor))
    ln_tp = ln_floor + gate * (np.log(t_px) - ln_floor)
    tp_px = np.exp(ln_tp)
    shown = np.minimum(safe, white)                        # the pull starts from what the panel SHOWS (it clips at white)
    pulled = np.exp(np.log(shown) + w_px * even * (ln_tp - np.log(shown)))
    pulled = np.maximum(pulled, np.minimum(b_px, safe))    # never below the background, never above the pixel itself
    out_m = np.where(m > tp_px, pulled, safe)
    acts = (w_px > 0.0) & (m > 0.0) & (m > tp_px) & (out_m < safe * (1.0 - PULL_EPS))
    return {"out": out_m, "acts": acts, "pull_gate": gate, "pull_threshold": tp_px + 0.0 * m}


def balance_image(model: FaldModel, img: np.ndarray, sp: StarfieldParams) -> dict:
    """The balanced request image (``img``: (3, h, w) as-if-white nits) + the evidence: the zone fields of the module
    docstring's item 9 and the per-pixel formula below it."""
    z = zone_plan(model, img, sp)
    gate = z["gate"]
    n3 = _box(gate, 1, np.sum)
    carry = _box(z["w0"], 1, np.sum) / np.maximum(n3, 1.0) * (1.0 - _smoothstep(sp.nb_lo, sp.nb_hi, z["solid"]))
    w0_field = np.where(gate >= 1.0, z["w0"], carry + (z["w0"] - carry) * gate)   # (w0 > 0 only where G > 0)
    ln_t = np.log(np.maximum(np.where(z["target"] > 0.0, z["target"], model.p.white_nits), 1e-12))
    lp = np.log(np.maximum(z["peak"], 1e-12))
    ln_pk = np.where(gate >= 1.0, lp, ln_t + (lp - ln_t) * gate)
    # per pixel
    near_px = _bilinear_zones(model, z["near"])
    gate_px = _nearest_zones(model, gate)                  # the own-zone gate
    w_px = gate_px * _bilinear_zones(model, w0_field) * (1.0 - _smoothstep(sp.nb_lo, sp.nb_hi, near_px))
    t_px = np.exp(_bilinear_zones(model, ln_t))
    b_px = np.exp(_bilinear_zones(model, np.log(np.maximum(z["b"], 1e-12))))          # >= 1e-12: a black sky gates fully open
    pk_px = np.exp(_bilinear_zones(model, ln_pk))
    m = np.max(img, axis=0)
    safe = np.maximum(m, 1e-12)
    r = pixel_rule(m, w_px, t_px, b_px, pk_px, float(np.clip(sp.even, 0.0, 1.0)),
                   float(model.p.white_nits))
    out_m, tp_px = r["out"], r["pull_threshold"]
    acts = r["acts"]                                       # (needs w_px > 0, so G > 0)
    scale = np.where(acts, out_m / safe, 1.0)              # exactly 1 wherever nothing acts: BIT-identical content
    return {"img": img * scale[None], "scale": scale, "w_pixel": w_px, "target_pixel": t_px, "w_field": w0_field,
            "near_pixel": near_px, "b_pixel": b_px, "peak_pixel": pk_px, "gate_pixel": gate_px, "pull_gate": r["pull_gate"],
            "pull_threshold_pixel": tp_px, **z}


def predict(model: FaldModel, img: np.ndarray, sp: StarfieldParams) -> dict:
    """What the model says the panel shows without / with the balancing: luminance fields, the zone drives and their
    spread over the zones that carry star-like content (the unevenness the feature is after)."""
    out = balance_image(model, img, sp)
    y0 = model.forward_img(img)
    y1 = model.forward_img(out["img"])
    sel = out["sparse"] > 0.5

    def spread(d):
        v = d[sel]
        return float(v.std() / max(v.mean(), 1e-12)) if v.size else 0.0

    dark = np.max(img, axis=0) <= np.maximum(0.0, np.percentile(np.max(img, axis=0), 50))
    lum0, lum1 = y0["y"].sum(axis=0), y1["y"].sum(axis=0)
    return {"balanced": out, "y_off": lum0, "y_on": lum1, "drives_off": y0["drives"], "drives_on": y1["drives"],
            "drive_spread_off": spread(y0["drives"]), "drive_spread_on": spread(y1["drives"]),
            "veil_off": float(lum0[dark].mean()), "veil_on": float(lum1[dark].mean()),
            "veil_std_off": float(lum0[dark].std()), "veil_std_on": float(lum1[dark].std())}
