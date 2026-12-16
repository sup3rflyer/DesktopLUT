"""numpy emulation of the DesktopLUT FALD layer (src/fald_shader.h + FaldRunPasses in src/fald.cpp), both
transfers (0 PQ / HDR, 1 gamma / ACM SDR). Every step follows the HLSL line for line; float32 where the GPU
stores textures (R32F), the output frame FP16. Inputs: a parsed panel file (:func:`dlc.fald.panelfile.read_panel_file`)
and a full-resolution scRGB frame (H, W, 3).

Origin: the 2026-09-15 SDR verification (work guide: "GPU = Python is proven at 2 nits" — bit-exact vs a real
``fald_dump``). Kept in the tree so the temporal drive state (:class:`GpuDriveState`, pass 1b; the panel-clock mode
3 :class:`GpuPanelDriveState`, pass 1c — reference :mod:`dlc.fald.paneltime`) and later
shader changes have an offline GPU-order reference next to the model-side one (:mod:`dlc.fald.temporal`).
Both pedestal modes: pedMode 0 (white, one common factor) and pedMode 1 (``ped_mode=1`` with a file that carries a
leak colour: the HLSL PedestalTerm's split — the white part under the correction's fade, the colour part a1 - a0 at
chromaGain under the B_est fade x its own pixel-luminance fade chromaLo..chromaHi; the CB words 36-42 as FillCB
writes them, tmin * m_c in float32).

Black-frame LED boost (FLD4 panel files, work guide C12): the statistic pass also writes each zone's NON-BLACK flag
(full-resolution pixel counts — the model's :meth:`FaldModel.active_zone_fraction` counts scale-5 raster pixels, so
the two agree on lattice-aligned / >= 5-px content; the file's zone rule, FLD4 word 53: LIT-or-DIM or, work guide C12b,
LIT-or-MEAN with the zone's float32 sum of nits^gamma in the shader's thread / reduction order), pass 1a turns the count into the frame's boost
(:func:`dlc.fald.panelfile.boost_of_count`), the conv pass multiplies B_true by it — per round, on the frame the
panel receives (round 0 the source, round 1 the corrected frame), never filtered by the temporal state. A file
without a LUT runs none of it.

Starfield balancing (work guide S1; the rules = the module docstring of :mod:`dlc.fald.starfield`, the reference):
``run(..., star=StarfieldParams)`` runs the three star passes on the SOURCE frame at FULL resolution
(:meth:`Emu.star_stat` = S0 ``g_faldStarStatSource``; :meth:`Emu.star_plan` = S1 ``g_faldStarWeightSource`` + S2
``g_faldStarPlanSource``) and then feeds ``Balance(source)`` (:meth:`Emu.balance`, the HLSL ``Balance``: the zone
fields sampled bilinearly between zone centres, clamped — the same sampler maths as the fine-grid fields —, the
gate G of the pixel's OWN zone loaded nearest) to everything downstream: both statistic rounds, the boost
flags, Correct, the output. ``star=None`` runs none of it (the previous emulator, bit for bit). The reference works on
the model's scale-5 raster, the emulator on full-resolution pixels: they agree on raster-aligned content (>= 5-px
features), where the centre pixel of every 5 x 5 block has exactly the raster pixel's bilinear coordinates.

EXACTNESS against a real device (WARP, 2026-09-20): a D3D11 device's bilinear sampler weighs with 8-bit sub-texel
fractions — a 48-texel field stretched over 3840 px shows it (with float64 weights a sampled zone field small at the foot
of a ramp sat up to ~2 % apart). ``Emu(..., subtexel_bits=8)`` forms the sampler fractions (zone AND fine-grid textures
AND the drive-curve LUT) the same way. The default stays float64 (the comparisons against the reference need the exact
coordinates); it is not an order-of-operations difference.
HOW the device forms the 8-bit fraction differs (probe 2026-09-23, :func:`sampler_truncates`): a hardware GPU (RTX 5090)
rounds it to nearest on every axis (``sampler="hw"``, the default); the WARP software device TRUNCATES it on x when the
texture's width is a power of two and on y when both its dimensions are. A replay of WARP dumps passes ``sampler="warp"``.
Found on a few-zone lattice (work guide C14): 8 x 6 zones at 960 x 540 = zone textures 8 wide, the fine grid 64 wide, the
curve LUT 1024 — with the rounding model the output sat up to 106 FP16 steps off at the top zone row (a zone field
stepping steeply between a lit corner zone and its neighbour, sampled at a fraction of 0.054: half a 1/256 step is 3.6 % of
the interpolated value), with WARP's rule every pixel is within one step and the drives equal (also 7 x 5, 16 x 8 and
4 x 4 lattices, lattice origins != 0, temporal mode 3).
The 12 x 12 WARP lattices of the earlier gates (12 / 96 texels) round on WARP too — only their curve LUT truncates."""
from __future__ import annotations

from typing import Optional

import numpy as np
from scipy.signal import convolve2d

from .panelfile import boost_of_count
from .starfield import StarfieldParams, star_span
from .temporal import MODE_BOTH, MODE_OFF, MODE_TRUE_ONLY, alpha_from_tau

f32 = np.float32
KNEE_START = 0.9          # FALD_KNEE_START / FALD_KNEE_CAP_TRUST (fald_shader.h; correct.py pins them equal)
KNEE_CAP_TRUST = 1.0
STAR_SPECK_LO = 0.25      # FALD_STAR_SPECK_LO (fald_shader.h Balance; starfield.SPECK_LO)
STAR_EVEN_REACH_MAX = 12  # FALD_STAR_EVEN_REACH_MAX / FALD_STAR_REACH_MAX (shared/fald_starfield.h FaldSanitizeStarfieldFields)
STAR_REACH_MAX = 4
STAR_FLAT_ABS = 1e-6      # FALD_STAR_FLAT_ABS / _REL (fald_shader.h star statistic; starfield.FLAT_ABS / FLAT_REL): a zone whose
STAR_FLAT_REL = 0.02      # peak is not more than max(ABS, REL * peak) above its background has no speck: not star-like
ZONE_SLICE_PX = 4096      # FALD_ZONE_SLICE_PX (fald_shader.h, work guide C14): pixels per thread group of a zone sweep
STAR_PULL_EPS = 1e-5      # FALD_STAR_PULL_EPS (starfield.PULL_EPS): a pull ending this close to the pixel itself is no pull
STAR_GATE_LO, STAR_GATE_HI = 1.0, 2.0   # FALD_STAR_GATE_LO / _HI (starfield.GATE_LO / GATE_HI): the pull threshold over target / background
STAR_FLANK_PX = 2         # FALD_STAR_FLANK_PX (starfield.FLANK_PX; the other side's reach is CB word 87 starSpan = star_span(area_hi))
STAR_PROBE_F0, STAR_PROBE_F1 = 1.25, 2.0   # FALD_STAR_PROBE_F0 / _F1 (starfield.PROBE_F0 / PROBE_F1): the probe met something brighter
STAR_PROBE_MAX = 64       # the probe's groupshared slots per direction (S0 pN = min(2 starSpan, 64))
STAR_GATE_INV = 10.0      # FALD_STAR_GATE_INV (starfield.GATE_INV): the zone gate G = saturate(10 sparse)
SAMPLER_HW, SAMPLER_WARP = "hw", "warp"     # how the device forms a bilinear sampler's sub-texel fraction (sampler_truncates)


def _pow2(n: int) -> bool:
    return n > 0 and (n & (n - 1)) == 0


def sampler_truncates(sampler: str, width: int, height: int) -> tuple[bool, bool]:
    """(x, y): whether the device TRUNCATES a width x height texture's bilinear sub-texel fraction on that axis instead of
    rounding it to nearest. Measured 2026-09-23 (a D3D11 probe: R32F / R32G32F / R32G32B32A32F textures, SampleLevel in pixel
    and compute shaders alike, the 26 sizes of DLC tests/test_fald_sampler_model.py; an independent re-probe, 54 sizes up to
    8192 x 2, clamp / border / wrap, Sample too, agrees): a hardware GPU (RTX 5090) rounds on every axis; WARP truncates
    (floor, toward -inf) x when the WIDTH is a power of two and y when BOTH dimensions are (8 x 6: x truncated, y rounded;
    6 x 8 and 48 x 64: both rounded; 4 x 4, 16 x 16, 128 x 32: both truncated). Ties: WARP rounds half to even on its float32
    coordinate, the 5090 half up; the twin (np.round, float64 coordinates) differs only within float32 precision of a tie."""
    if sampler == SAMPLER_HW:
        return False, False
    if sampler == SAMPLER_WARP:
        return _pow2(int(width)), _pow2(int(width)) and _pow2(int(height))
    raise ValueError(f"sampler must be {SAMPLER_HW!r} or {SAMPLER_WARP!r}, got {sampler!r}")


def smoothstep(a, b, x):
    t = np.clip((x - a) / (b - a), 0.0, 1.0)
    return t * t * (3.0 - 2.0 * t)


def star_smooth(lo, hi, x):
    """HLSL StarSmooth = starfield._smoothstep: the denominator floor makes lo == hi a step at lo."""
    t = np.clip((x - lo) / max(hi - lo, 1e-12), 0.0, 1.0)
    return t * t * (3.0 - 2.0 * t)


def clamp_star(sp: StarfieldParams) -> StarfieldParams:
    """C++ FaldStarfieldClamp: the ranges the settings / pipe / CB enforce (the reference clips even and
    strength itself; the reaches and the ordered smoothstep pairs are the C++ side's)."""
    from dataclasses import replace
    c = lambda v, lo, hi: float(min(max(float(v), lo), hi))
    area_lo = c(sp.area_lo, 0.0, 1e6); nb_lo = c(sp.nb_lo, 0.0, 1.0)
    return replace(sp, even=c(sp.even, 0.0, 1.0), target_gain=c(sp.target_gain, 0.05, 2.0),
                   target_sigma=c(sp.target_sigma, 0.0, 4.0), keep_nits=c(sp.keep_nits, 0.0, 10000.0),
                   even_reach=int(min(max(int(sp.even_reach), 0), STAR_EVEN_REACH_MAX)), cap_nits=c(sp.cap_nits, 0.0, 10000.0),
                   strength=c(sp.strength, 0.0, 1.0), area_lo=area_lo, area_hi=max(c(sp.area_hi, 0.0, 1e6), area_lo),
                   peak_hi=c(sp.peak_hi, 0.0, 10000.0), reach=int(min(max(int(sp.reach), 0), STAR_REACH_MAX)),
                   nb_lo=nb_lo, nb_hi=max(c(sp.nb_hi, 0.0, 1.0), nb_lo))


def _box32(a, r, fn):
    """(2r+1)^2 zone neighbourhood, zero outside the lattice (the HLSL loops skip out-of-range zones), float32."""
    a = a.astype(np.float32)
    if r <= 0:
        return a.copy()
    rows, cols = a.shape
    pad = np.pad(a, r, mode="constant")
    out = None
    for dy in range(-r, r + 1):                  # the shader's loop order: dy outer, dx inner
        for dx in range(-r, r + 1):
            v = pad[r + dy: r + dy + rows, r + dx: r + dx + cols]
            out = v.copy() if out is None else fn(out, v)
    return out.astype(np.float32)


def _box32_tapered(a, r):
    """S2's target sums: (2r+1)^2 neighbourhood, zone weight (r + 1 - d) / (r + 1) with d the chebyshev distance, zero
    outside the lattice, accumulated in float32 in the shader's loop order."""
    a = a.astype(np.float32)
    rows, cols = a.shape
    pad = np.pad(a, r, mode="constant")
    out = np.zeros_like(a)
    for dy in range(-r, r + 1):
        for dx in range(-r, r + 1):
            k = f32(r + 1 - max(abs(dx), abs(dy))) / f32(r + 1)
            out = (out + pad[r + dy: r + dy + rows, r + dx: r + dx + cols] * k).astype(np.float32)
    return out


def srgb_oetf(L):
    L = np.clip(L, 0.0, 1.0)
    return np.where(L <= 0.0031308, 12.92 * L, 1.055 * np.power(L, 1.0 / 2.4) - 0.055)


def srgb_eotf(V):
    V = np.clip(V, 0.0, 1.0)
    return np.where(V <= 0.04045, V / 12.92, np.power((V + 0.055) / 1.055, 2.4))


BT709_TO_BT2020 = np.array([[0.6274040, 0.3292820, 0.0433136], [0.0690970, 0.9195400, 0.0113612], [0.0163916, 0.0880132, 0.8955950]])
BT2020_TO_BT709 = np.array([[1.6604910, -0.5876411, -0.0728499], [-0.1245505, 1.1328999, -0.0083494], [-0.0181508, -0.1005789, 1.1187297]])


def trunc_half(v):
    """float -> IEEE half, truncating toward zero (normal range) — how the FP16 render target stored the dump."""
    v = np.asarray(v, dtype=np.float64)
    a = np.abs(v)
    _, e = np.frexp(np.maximum(a, 2.0 ** -14))      # a = m * 2^e, m in [0.5, 1)
    step = 2.0 ** (e - 1) / 1024.0
    step = np.maximum(step, 2.0 ** -14 / 1024.0)
    return (np.sign(v) * np.floor(a / step) * step).astype(np.float16)


class GpuDriveState:
    """The GPU side of :class:`dlc.fald.temporal.DriveState`: pass 1b ``g_faldTemporalSource`` on the R32F drive
    textures. ``tempInit`` (state texture not yet valid) copies the instantaneous drive; otherwise
    ``s + a * (d - s)`` with ``a = d > s ? aRise : aFall``, all float32. ``commit`` = the CopyResource after round 1."""

    def __init__(self, mode: int = MODE_OFF, tau_rise_ms: float = 0.0, tau_fall_ms: float = 0.0, dt_ms: float = 1000.0 / 60.0,
                 delay_frames: int = 0):
        self.mode = int(mode)
        self.alpha_rise = f32(alpha_from_tau(tau_rise_ms, dt_ms))
        self.alpha_fall = f32(alpha_from_tau(tau_fall_ms, dt_ms))
        self.delay = int(delay_frames)
        self.state: Optional[np.ndarray] = None
        self.ring: list[np.ndarray] = []      # committed instantaneous maps, oldest first (C++ FaldResources::delayTex)

    def delayed(self, d: np.ndarray) -> np.ndarray:
        """The t4 binding of the temporal pass: ring[head - delay] once the ring holds enough maps, else driveTex."""
        if self.mode == MODE_OFF or self.delay <= 0 or len(self.ring) < self.delay:
            return d.astype(np.float32)
        return self.ring[-self.delay]

    def filtered(self, d: np.ndarray) -> np.ndarray:
        d = self.delayed(d)
        if self.mode == MODE_OFF or self.state is None:
            return d.copy()
        a = np.where(d > self.state, self.alpha_rise, self.alpha_fall).astype(np.float32)
        return (self.state + a * (d - self.state)).astype(np.float32)

    def pair(self, d: np.ndarray) -> tuple[np.ndarray, np.ndarray]:
        """(drive for K_true, drive for K_est) — what RunConv binds at t4 / t10."""
        f = self.filtered(d)
        if self.mode == MODE_TRUE_ONLY:
            return f, d.astype(np.float32)
        if self.mode == MODE_BOTH:
            return f, f
        return d.astype(np.float32), d.astype(np.float32)

    def commit(self, d: np.ndarray) -> None:
        if self.mode == MODE_OFF:
            self.state = None
            self.ring = []
            return
        self.state = self.filtered(d)
        if self.delay > 0:
            self.ring.append(d.astype(np.float32).copy())
            del self.ring[:-self.delay]


def clock_factors32(n_a: int, k: int, closure: float, parity: int) -> tuple:
    """C++ ``FaldPanelClockFactors`` (float32, the same operation order): the six CB words of the panel-clock pass —
    ``(true0, est0, true1, est1, w0, w1)``. Per parity clock p the blend toward the previous frame's drives that makes
    its LED state OF this frame's first refresh (``true``) and of the refresh before it (``est``):
    a = 1 − (1 − closure)^ticks, the power by repeated float32 multiplication; ticks = :func:`paneltime.clock_ticks`.
    ``parity`` −1 (unknown) weighs both clocks ½, 0 / 1 that clock alone. k > ``MAX_REFRESHES`` (a long static pause):
    all four exactly 1 — the panel has settled on the previous frame."""
    from .paneltime import CLOSURE_MAX, CLOSURE_MIN, MAX_REFRESHES, clock_ticks
    q = f32(1.0) - f32(min(max(float(closure), CLOSURE_MIN), CLOSURE_MAX))

    def a(ticks):
        r = f32(1.0)
        for _ in range(ticks):
            r = f32(r * q)
        return f32(f32(1.0) - r)
    w = (f32(0.5), f32(0.5)) if parity not in (0, 1) else ((f32(1.0), f32(0.0)) if parity == 0 else (f32(0.0), f32(1.0)))
    if k > MAX_REFRESHES:
        return f32(1.0), f32(1.0), f32(1.0), f32(1.0), w[0], w[1]
    (ts0, tp0), (ts1, tp1) = clock_ticks(n_a, k, 0), clock_ticks(n_a, k, 1)
    return a(ts0), a(tp0), a(ts1), a(tp1), w[0], w[1]


# The clock at rest's flags (shared/fald_temporal.h FALD_CLOCK_REST_*; CB word 45). Pinned against the header by DLC
# tests/test_fald_paneltime_gpu.py.
REST_ALLOWED = 1      # pass 1c may rest this run
REST_RESET = 2        # the watch starts its per-zone levels over (the first clock run after a seed)
REST_STILL = 4        # no run with new content committed the target since the last watch


def clock_robust_true32(t0, e0, t1, e1, w0, w1, est) -> np.ndarray:
    """Pass 1c's unknown-parity B_true map (float32, the HLSL's order): tr = w0 (t0 - e0) + w1 (t1 - e1), lim = CAP x
    est, est + clamp(tr, -lim, lim); :func:`paneltime.robust_transient` is the float64 reference."""
    from .paneltime import ROBUST_CAP
    tr = (w0 * (t0 - e0).astype(np.float32) + w1 * (t1 - e1).astype(np.float32)).astype(np.float32)
    lim = (f32(ROBUST_CAP) * est).astype(np.float32)
    return (est + np.minimum(np.maximum(tr, -lim), lim)).astype(np.float32)


class GpuPanelDriveState:
    """The GPU side of :class:`dlc.fald.paneltime.PanelDriveState` — temporal mode 3 "panel clock" (work guide C13):
    pass 1c ``g_faldPanelClockSource`` on the R32F zone textures, driven like the C++ ``FaldRunPasses``.

    Per frame: :meth:`advance` (``refreshes`` = k, the panel refreshes elapsed since the previous frame was first shown;
    C++ ``FaldPanelClockStep`` / :class:`paneltime.RefreshGrid` derive it from the run times on a phase-locked grid) runs the pass ONCE before round 0 — both parity clocks' LED
    states move toward ``d_prev`` (the previous frame's round-1 instantaneous drives) by the CPU-side blend factors
    (:func:`clock_factors32`; beyond ``MAX_REFRESHES`` exactly 1: a long pause is NOT a reset), in place, and the weighted
    maps for B_true / B_est are written; :meth:`pair` = what RunConv binds in BOTH rounds (the state of a frame depends on
    past frames only); :meth:`commit` = ``d_prev`` <- this frame's round-1 drives. k = 0 (a second frame inside one
    refresh): nothing advances, the previous frame's maps are read again and the commit REPLACES the target (the later
    frame is the one the panel shows); inside the seeding refresh (n = 0) it re-seeds. With no valid state (first frame,
    after :meth:`reset` = the C++ reset rules) the pass does not run, both rounds see their own instantaneous drives (the
    stateless layer) and the commit seeds both clocks with the round-1 drives: the panel is taken as settled on it.

    THE CLOCK AT REST (shared/fald_temporal.h above ``FALD_CLOCK_REST_ALLOWED``; the C++ ``FaldClockRestBegin`` /
    ``FaldTemporalEndRun`` bookkeeping + the HLSL watch pass 1c-0 ``g_faldPanelClockWatchSource``): every clock run (k >= 1
    with a valid state) is numbered (:attr:`run_seq`) and given the flags :data:`REST_RESET` (the first clock run after a
    seed / reset: the per-zone :attr:`levels` start over and it never rests), :data:`REST_STILL` (no commit with
    ``new_content`` since the previous clock run) and :data:`REST_ALLOWED` (otherwise, while :attr:`rest_enabled`). The
    watch keeps per zone (c, q, n, 0) — the target last seen, the distinct one before it, the returns in a row — exactly as
    the HLSL does in float32, and a zone is confined when both clocks' states (before this run's advance) lie between the
    pair's two targets (n >= 2) or equal c bit for bit. All confined and allowed: AT REST — the states and both maps stand
    (the refresh index and the factors still advance: CPU bookkeeping). :attr:`words` = the GPU words buffer
    ([0] the last clock run with a zone not confined, [1] this run's number, [2] its flags, [3] 0); it and the run number
    live with the resources (the constructor), not with the state (:meth:`reset`), like the C++. :attr:`at_rest` = the last
    clock run rested (a k = 0 run keeps it; :meth:`reset` clears it), :attr:`rest_runs` = how many clock runs rested.
    ``rest=False`` = ``g_faldClockRestOverride = 0``: the clock never rests (the arithmetic before the rule, bit for bit)."""

    def __init__(self, closure: float = 0.72, parity: int = -1, rest: bool = True):
        from .paneltime import CLOSURE_MAX, CLOSURE_MIN, MODE_PANEL
        self.mode = MODE_PANEL
        self.closure = float(min(max(float(closure), CLOSURE_MIN), CLOSURE_MAX))
        from .paneltime import PARITY_MEAN
        self.parity = int(parity) if parity in (0, 1, PARITY_MEAN) else -1   # -2 = the plain mean (the A/B's legacy arm)
        self.rest_enabled = bool(rest)                # False = g_faldClockRestOverride 0 (never rests)
        self.run_seq = 0                              # C++ clkRunSeq: the number of the last clock run (uint32, 0 = none)
        self.rest_flags = 0                           # C++ clkRestFlags: the last clock run's CB word 45
        self.words = np.zeros(4, dtype=np.uint32)     # the watch's words buffer (zeroed at creation, kept across resets)
        self.levels: Optional[np.ndarray] = None      # (rows, cols, 4) float32 (c, q, n, 0); None = never written
        self.target_from_content = False              # C++ clkTargetFromContent (kept across resets, like the C++)
        self.rest_runs = 0                            # clock runs that rested (C++ clkRestRuns, without the readback lag)
        self.reset()

    def reset(self) -> None:
        self.s: Optional[list[np.ndarray]] = None     # [S_0, S_1] (C++ FaldResources::clkStateTex)
        self.d_prev: Optional[np.ndarray] = None      # C++ clkPrevTex
        self.n = 0                                    # refresh index of the last committed frame (parity arithmetic)
        self.true: Optional[np.ndarray] = None        # this frame's maps (C++ driveFiltTex / clkEstTex)
        self.est: Optional[np.ndarray] = None
        self.factors: Optional[tuple] = None
        self.levels_valid = False                     # C++ clkLevelsValid: the next clock run starts the levels over
        self.at_rest = False                          # the last clock run rested (cleared like C++ clkRestKnown)

    def _rest_begin(self) -> int:
        """C++ ``FaldClockRestBegin``: number the clock run and give it its flags."""
        self.run_seq = (self.run_seq + 1) & 0xFFFFFFFF
        if self.run_seq == 0:                         # (wrapped: start over)
            self.run_seq = 1
            self.levels_valid = False
        f = 0
        if not self.levels_valid:
            f |= REST_RESET
        elif self.rest_enabled:
            f |= REST_ALLOWED
        if not self.target_from_content:
            f |= REST_STILL
        self.rest_flags = f
        self.levels_valid = True
        self.target_from_content = False
        return f

    def _watch(self, flags: int) -> bool:
        """HLSL pass 1c-0 (``g_faldPanelClockWatchSource``), float32, exact comparisons; returns "at rest" the way pass 1c
        decides it (ALLOWED and the words' mark is not this run's number). Reads the states BEFORE this run's advance."""
        d = np.asarray(self.d_prev, dtype=np.float32)
        s0, s1 = self.s
        seq = np.uint32(self.run_seq)
        self.words[1] = seq
        self.words[2] = np.uint32(flags)
        if (flags & REST_RESET) or self.levels is None:     # (None: only before any RESET, which the C++ cannot reach)
            lv = np.zeros(d.shape + (4,), dtype=np.float32)
            lv[..., 0] = d; lv[..., 1] = d
        else:
            lv = self.levels
            c, q, n = lv[..., 0], lv[..., 1], lv[..., 2]
            moved = d != c                                  # (a NaN target always "moves")
            if flags & REST_STILL:          # the loop moved it: (d, c, d == q ? min(n + 1, 2) : 0, 0)
                n_new = np.where(d == q, np.minimum(n + f32(1.0), f32(2.0)), f32(0.0)).astype(np.float32)
                q_new = c
            else:                           # the content moved it: no pair
                n_new = np.zeros_like(n)
                q_new = d
            new = np.stack([d, q_new, n_new, np.zeros_like(d)], axis=-1).astype(np.float32)
            lv = np.where(moved[..., None], new, lv).astype(np.float32)
        self.levels = lv
        c, q, pair = lv[..., 0], lv[..., 1], lv[..., 2] >= f32(2.0)
        lo = np.where(pair, np.minimum(c, q), c)
        hi = np.where(pair, np.maximum(c, q), c)
        confined = (s0 >= lo) & (s0 <= hi) & (s1 >= lo) & (s1 <= hi)      # NaN anywhere: False = not confined
        if not bool(np.all(confined)):
            self.words[0] = seq
        return bool(flags & REST_ALLOWED) and int(self.words[0]) != int(seq)

    def advance(self, refreshes: int = 1) -> None:
        if self.s is None:
            return
        k = int(refreshes)
        if k < 0:
            raise ValueError(f"refreshes must be >= 0, got {refreshes!r}")
        if k == 0:
            if self.n == 0:                           # still inside the seeding refresh: this frame replaces the seed
                self.reset()
            return                                    # else: the previous frame's maps stand, nothing advances
        aT0, aE0, aT1, aE1, w0, w1 = self.factors = clock_factors32(self.n, k, self.closure, self.parity)
        rest = self._watch(self._rest_begin())        # pass 1c-0, then pass 1c (which returns early at rest)
        self.at_rest = rest
        if rest:
            self.rest_runs += 1
            self.n += k                               # the C++ refresh index advances on the CPU; on the GPU nothing moves
            return
        d, (s0, s1) = self.d_prev, self.s
        g0 = (d - s0).astype(np.float32); g1 = (d - s1).astype(np.float32)
        t0 = (s0 + aT0 * g0).astype(np.float32); t1 = (s1 + aT1 * g1).astype(np.float32)
        e0 = (s0 + aE0 * g0).astype(np.float32); e1 = (s1 + aE1 * g1).astype(np.float32)
        self.est = (w0 * e0 + w1 * e1).astype(np.float32)
        if self.parity == -1:               # unknown: the robust combination (paneltime.robust_transient; HLSL pass 1c)
            self.true = clock_robust_true32(t0, e0, t1, e1, w0, w1, self.est)
        else:                               # known, or PARITY_MEAN (-2): the plain weighted mean (the FALD_CLOCK_MEAN variant)
            self.true = (w0 * t0 + w1 * t1).astype(np.float32)
        self.s = [t0, t1]
        self.n += k

    def pair(self, d: np.ndarray) -> tuple[np.ndarray, np.ndarray]:
        """(drive for K_true, drive for K_est) — what RunConv binds at t4 / t10 (both rounds the same maps)."""
        if self.true is None:
            return d.astype(np.float32), d.astype(np.float32)
        return self.true, self.est

    def commit(self, d: np.ndarray, new_content: bool = True) -> None:
        """``d_prev`` <- this frame's round-1 drives (seeding the clocks when there is no state). ``new_content`` = the
        C++ ``FaldTemporalEndRun(..., newContent)``: the host received a new frame (a captured / presented change), not a
        re-run of the same desktop for the settle hold. Default True: every caller hands the twin one received frame per
        call. Only False lets the watch form a toggle pair (:data:`REST_STILL`)."""
        d = d.astype(np.float32).copy()
        if self.s is None:
            self.s = [d.copy(), d.copy()]
            self.n = 0
        self.d_prev = d
        if new_content:
            self.target_from_content = True


def commit_temporal(temporal, d1, new_content: bool = True) -> None:
    """The end of a run's temporal bookkeeping: the panel clock takes ``new_content``, the first-order state does not."""
    if isinstance(temporal, GpuPanelDriveState):
        temporal.commit(d1, new_content=new_content)
    else:
        temporal.commit(d1)


class Emu:
    def __init__(self, o, width=3840, height=2160, ped_mode=0, subtexel_bits: Optional[int] = None, c15: bool = True,
                 sampler: str = SAMPLER_HW):
        self.o = o
        self.c15 = c15                         # C15: the knee's ceiling from the low-passed B_est (False = the pre-C15 shader)
        self.subtexel_bits = subtexel_bits     # None = exact sampler fractions; 8 = a D3D11 device's bilinear weights
        sampler_truncates(sampler, 1, 1)       # (validates the name)
        if sampler != SAMPLER_HW and not subtexel_bits:
            raise ValueError(f"sampler={sampler!r} models a device's sub-texel fraction: give subtexel_bits (8)")
        self.sampler = sampler                 # with subtexel_bits: "hw" rounds the fraction, "warp" = WARP's rule
        self.W, self.H = width, height
        self.white = float(o["white"]); self.gamma = float(o["sdrGamma"]); self.transfer = o["transfer"]
        self.sub = o["sub"]; self.cols = o["cols"]; self.rows = o["rows"]; self.cw = o["cellW"]; self.ch = o["cellH"]
        self.latW = int(o.get("latW", self.cols * self.cw))
        self.latH = int(o.get("latH", self.rows * self.ch))
        self.fractional = bool(o.get("fractional", self.latW != self.cols * self.cw or self.latH != self.rows * self.ch))
        # Zone edges matching HLSL ZoneEdgeX / ZoneEdgeY (shared/fald_shader.h)
        self.x_edges = [(2 * c * self.latW + self.cols - 1) // (2 * self.cols) for c in range(self.cols + 1)]
        self.y_edges = [(2 * r * self.latH + self.rows - 1) // (2 * self.rows) for r in range(self.rows + 1)]
        self.zw = np.diff(self.x_edges).astype(np.int64)
        self.zh = np.diff(self.y_edges).astype(np.int64)
        self.ox, self.oy = int(o.get("originX", 0)), int(o.get("originY", 0))
        self.floor = float(o["driveFloor"]); self.area0 = float(o["area0"])
        # P10 zone statistic (FLD5 words 42-46): 0 = area, 1 = the context statistic
        self.statKind = int(o.get("statKind", 0))
        self.ctxM0, self.ctxGLit = f32(o.get("ctxM0", 1.9645)), f32(o.get("ctxGLit", 0.0556))
        self.ctxFloor, self.ctxEps = f32(o.get("ctxFloor", 0.1539)), f32(o.get("ctxEps", 0.05))
        self.fadeLo, self.fadeHi = float(o["fadeLo"]), float(o["fadeHi"])
        self.lumLo, self.lumHi = float(o["lumFadeLo"]), float(o["lumFadeHi"])
        self.gmin, self.gmax = float(o["gainMin"]), float(o["gainMax"])
        self.tmin = float(o["tmin"])
        self.sigma = float(f32(o["gainSmoothCells"]) * f32(o["sub"]))
        self.pedMode = 1 if (ped_mode == 1 and o["hasPedColour"]) else 0
        # CB words 36-42 (src/fald.cpp FillCB): tminR/G/B = tmin * the file's leak colour (float32), the colour part's
        # strength and its own pixel-luminance fade (-1 = follow lumFade; 0 / 0 = none)
        ped_rgb = o.get("pedRGB", (1.0, 1.0, 1.0))
        self.tminRGB = np.array([float(f32(f32(o["tmin"]) * f32(m))) for m in ped_rgb], dtype=np.float64)
        self.chromaGain = float(o.get("chromaGain", 1.0))
        clo, chi = float(o.get("chromaLo", -1.0)), float(o.get("chromaHi", -1.0))
        self.chromaLo = self.lumLo if clo < 0.0 else clo
        self.chromaHi = self.lumHi if chi < 0.0 else chi
        # black-frame LED boost (CB word 34 boostN + words 48-51); 0 = no LUT in the file: the passes below are skipped
        self.boostN = int(o.get("boostN", 0)) if o.get("hasBoost") else 0
        self.litNits, self.litFrac = f32(o.get("boostLitNits", 0.35)), f32(o.get("boostLitFrac", 0.0))
        self.dimNits, self.dimFrac = f32(o.get("boostDimNits", 0.011)), f32(o.get("boostDimFrac", 0.19))
        # the zone rule (CB words 72-74, work guide C12b): 0 = LIT-or-DIM, 1 = LIT-or-MEAN
        self.boostRule = int(o.get("boostRule", 0))
        self.meanGamma, self.meanThresh = f32(o.get("boostMeanGamma", 0.62)), f32(o.get("boostMeanThresh", 0.0693))
        self.flatT = self.conv(np.ones((self.rows, self.cols)), o["kTrue"])
        self.flatE = self.conv(np.ones((self.rows, self.cols)), o["kEst"])
        # bilinear sample tables for pixel centres (SampleLevel, linear, clamp) — FineUV with the lattice origin removed
        S = self.sub
        xt = (np.arange(self.W) - self.ox + 0.5) / self.latW * (self.cols * S) - 0.5
        yt = (np.arange(self.H) - self.oy + 0.5) / self.latH * (self.rows * S) - 0.5
        tx, ty = sampler_truncates(sampler, self.cols * S, self.rows * S)
        self.bx = self._axis(xt, self.cols * S, tx)
        self.by = self._axis(yt, self.rows * S, ty)
        # the same sampler on a cols x rows texture (one texel per zone): texel coordinate (px - origin + 0.5) / pitch - 0.5
        # = starfield._bilinear_zones — between zone CENTRES, the border zones held outside the outermost centres
        tx, ty = sampler_truncates(sampler, self.cols, self.rows)
        self.zx = self._axis((np.arange(self.W) - self.ox + 0.5) * self.cols / self.latW - 0.5, self.cols, tx)
        self.zy = self._axis((np.arange(self.H) - self.oy + 0.5) * self.rows / self.latH - 0.5, self.rows, ty)
        self.curve_trunc = sampler_truncates(sampler, int(o["curveN"]), 1)[0]   # the drive-curve LUT: curveN x 1
        xs = np.arange(self.W); ys = np.arange(self.H)
        self.in_lattice = ((ys >= self.oy) & (ys < self.oy + self.latH))[:, None] & \
                          ((xs >= self.ox) & (xs < self.ox + self.latW))[None, :]

    def _axis(self, t, n, trunc=False):
        i0 = np.floor(t).astype(int)
        return np.clip(i0, 0, n - 1), np.clip(i0 + 1, 0, n - 1), self._subtexel(t - i0, trunc)

    def _subtexel(self, fr, trunc):
        """The sampler's weight of the upper texel: exact (subtexel_bits None) or the device's subtexel_bits-bit fraction,
        rounded to nearest or truncated (``trunc``: :func:`sampler_truncates` for this texture and axis). A fraction that
        rounds up to 1 puts the whole weight on the upper texel, as the device does."""
        if not self.subtexel_bits:
            return fr
        s = float(1 << int(self.subtexel_bits))
        return (np.floor(fr * s) if trunc else np.round(fr * s)) / s

    def sample(self, T):
        y0, y1, fy = self.by; x0, x1, fx = self.bx
        Ty = T[y0] * (1 - fy)[:, None] + T[y1] * fy[:, None]
        return Ty[:, x0] * (1 - fx)[None] + Ty[:, x1] * fx[None]

    def sample_zone(self, Z):
        """SampleLevel(linearClamp, FineUV(px)) on a cols x rows zone texture, for every frame pixel."""
        y0, y1, fy = self.zy; x0, x1, fx = self.zx
        Z = Z.astype(np.float64)
        Zy = Z[y0] * (1 - fy)[:, None] + Z[y1] * fy[:, None]
        return Zy[:, x0] * (1 - fx)[None] + Zy[:, x1] * fx[None]

    # ---- starfield balancing (work guide S1): passes S0 / S1 / S2 + Balance
    def star_stat(self, img, sp: StarfieldParams):
        """S0, g_faldStarStatSource on the SOURCE frame, float32 (starfield.py docstring items 1-5): peak, lit sum,
        sparse, solid per zone from the layer's floored statistic, and — over ALL the zone's pixels, no drive-floor
        gate — the background b = max(darkest pixel, 0.75 max(geometric mean - 4 eps, 0)), the un-gated sum, the lit area
        ABOVE the background inside the zone a_eff = (sum - b n) / (peak_all - b), and with the cross-run probe's the
        feature's whole ``area``; gate = the zone gate G (spk = G > 0). A zone whose peak is within max(STAR_FLAT_ABS,
        STAR_FLAT_REL x peak) of its background is flat: not star-like, never divided.
        The textures: stat (t16) = peak, gate, sparse, solid; bg (t19) = ln_b, arg, total, area."""
        eps = np.maximum(self.ctxEps, f32(1e-6))                       # HLSL bgEps
        s = np.minimum(img.max(axis=0), self.white)
        if not self.fractional:
            s = s[self.oy: self.oy + self.latH, self.ox: self.ox + self.latW]
            blocks = s.reshape(self.rows, self.ch, self.cols, self.cw)
            lit = blocks > self.floor
            peak = np.where(lit, blocks, 0.0).max(axis=(1, 3)).astype(np.float32)
            total = np.where(lit, blocks, 0.0).astype(np.float32).sum(axis=(1, 3), dtype=np.float32)
            peak_all = blocks.max(axis=(1, 3)).astype(np.float32)
            b = blocks.min(axis=(1, 3)).astype(np.float32)
            sum_all = blocks.astype(np.float32).sum(axis=(1, 3), dtype=np.float32)
            n = f32(self.cw * self.ch)
            lsum = np.log(np.maximum(blocks, eps)).astype(np.float32).sum(axis=(1, 3), dtype=np.float32)   # gLnS: every file
            drive, _ = self._zone_drive_from_sums(peak, total, n, lsum)
            flat = blocks.astype(np.float32).transpose(0, 2, 1, 3).reshape(self.rows, self.cols, -1)
            ly_, lx_ = np.divmod(np.arange(self.ch * self.cw), self.cw)
            key = np.maximum(np.abs(2 * lx_ - (self.cw - 1)) * self.ch, np.abs(2 * ly_ - (self.ch - 1)) * self.cw).astype(np.int64)
            order = key * (self.cw * self.ch) + (self.cw * self.ch - 1 - np.arange(self.ch * self.cw))
            arg = np.argmax(np.where(flat >= flat.max(axis=2, keepdims=True), order[None, None, :], -1), axis=2)
        else:
            s = s[self.oy: self.oy + self.latH, self.ox: self.ox + self.latW].astype(np.float32)
            peak = np.zeros((self.rows, self.cols), dtype=np.float32)
            total = np.zeros((self.rows, self.cols), dtype=np.float32)
            peak_all = np.zeros((self.rows, self.cols), dtype=np.float32)
            b = np.zeros((self.rows, self.cols), dtype=np.float32)
            sum_all = np.zeros((self.rows, self.cols), dtype=np.float32)
            arg = np.zeros((self.rows, self.cols), dtype=np.int64)
            lsum = np.zeros((self.rows, self.cols), dtype=np.float32)
            n = (self.zh[:, None] * self.zw[None, :]).astype(np.float32)
            for r in range(self.rows):
                y0, y1 = self.y_edges[r], self.y_edges[r + 1]
                zh = y1 - y0
                for c in range(self.cols):
                    x0, x1 = self.x_edges[c], self.x_edges[c + 1]
                    zw = x1 - x0
                    blk = s[y0:y1, x0:x1]
                    lit = blk > self.floor
                    if np.any(lit):
                        peak[r, c] = float(np.where(lit, blk, 0.0).max())
                        total[r, c] = float(np.where(lit, blk, 0.0).sum(dtype=np.float32))
                    peak_all[r, c] = float(blk.max())
                    b[r, c] = float(blk.min())
                    sum_all[r, c] = float(blk.sum(dtype=np.float32))
                    lsum[r, c] = float(np.log(np.maximum(blk, eps)).astype(np.float32).sum(dtype=np.float32))
                    flat = blk.reshape(-1)
                    ly_, lx_ = np.divmod(np.arange(zh * zw), zw)
                    key = np.maximum(np.abs(2 * lx_ - (zw - 1)) * zh, np.abs(2 * ly_ - (zh - 1)) * zw).astype(np.int64)
                    order = key * (zw * zh) + (zw * zh - 1 - np.arange(zh * zw))
                    arg[r, c] = int(np.argmax(np.where(flat >= flat.max(), order, -1)))
            drive, _ = self._zone_drive_from_sums(peak, total, n, lsum)
        has = peak > 0
        gm = np.exp((lsum / n).astype(np.float32)).astype(np.float32)
        b = np.maximum(b, f32(0.75) * np.maximum(gm - f32(4.0) * eps, f32(0.0))).astype(np.float32)
        d_span = (peak_all - b).astype(np.float32)
        speck = d_span > np.maximum(f32(STAR_FLAT_ABS), f32(STAR_FLAT_REL) * peak_all)
        a_eff = np.where(speck, (sum_all - b * n) / np.maximum(d_span, f32(1e-12)), f32(0.0)).astype(np.float32)
        area, line_factor = self.star_probe(s, arg, peak_all, b, d_span, has & speck & (a_eff < f32(sp.area_hi)), a_eff,
                                            star_span(sp.area_hi))
        sparse = np.where(has & speck, (f32(1.0) - self._ss32(sp.area_lo, sp.area_hi, area)) * line_factor, f32(0.0)).astype(np.float32)
        if sp.peak_hi > 0.0:
            sparse = (sparse * (f32(1.0) - self._ss32(sp.peak_hi, 2.0 * sp.peak_hi, peak))).astype(np.float32)
        gate = np.clip(f32(STAR_GATE_INV) * sparse, f32(0.0), f32(1.0)).astype(np.float32)
        solid = np.where(has, (1.0 - sparse) * drive, 0.0)
        ln_b = np.log(np.maximum(b, f32(1e-12))).astype(np.float32)
        return {"peak": peak, "total": total, "sparse": sparse, "solid": solid.astype(np.float32),
                "b": b, "ln_b": ln_b, "sum_all": sum_all, "a_eff": a_eff, "area": area, "arg": arg, "gate": gate,
                "spk": gate > 0}

    @staticmethod
    def _ss32(lo, hi, x):
        """StarSmooth in float32 throughout (HLSL: t t (3 - 2 t), the denominator floored at 1e-12)."""
        lo, hi = f32(lo), f32(hi)
        t = np.clip((np.asarray(x, dtype=np.float32) - lo) / np.maximum(hi - lo, f32(1e-12)), f32(0.0), f32(1.0)).astype(np.float32)
        return (t * t * (f32(3.0) - f32(2.0) * t)).astype(np.float32)

    def star_probe(self, s, arg, peak_all, b, d_span, need, a_eff, span):
        """S0's cross-run probe (starfield.py docstring item 3), float32: from each ``need`` zone's brightest pixel (``arg``,
        zone-local index) +x, -x, +y, -y up to min(2 span, 64) px over the lattice pixels ``s`` (latH, latW); a run ends at the
        first pixel below b + 0.5 d_span or outside. Returns (area, lineFactor): a_eff and 1 where nothing is probed."""
        area, line_factor = a_eff.copy(), np.ones_like(a_eff)
        r, c = np.nonzero(need)
        n = min(2 * int(span), STAR_PROBE_MAX)
        if r.size == 0 or n <= 0:
            return area, line_factor
        s = np.asarray(s, dtype=np.float32)
        ly, lx = np.divmod(arg[r, c], self.zw[c])
        ay, ax = np.asarray(self.y_edges)[r] + ly, np.asarray(self.x_edges)[c] + lx
        thr = (b[r, c] + f32(0.5) * d_span[r, c]).astype(np.float32)
        steps = np.arange(1, n + 1)
        runs, tops = [], []
        for dy, dx in ((0, 1), (0, -1), (1, 0), (-1, 0)):             # dir 0..3 = +x, -x, +y, -y
            qy, qx = ay[:, None] + dy * steps, ax[:, None] + dx * steps
            inside = (qy >= 0) & (qy < s.shape[0]) & (qx >= 0) & (qx < s.shape[1])
            ps = np.where(inside, s[np.clip(qy, 0, s.shape[0] - 1), np.clip(qx, 0, s.shape[1] - 1)], f32(-1.0))
            alive = np.logical_and.accumulate(ps >= thr[:, None], axis=1)
            runs.append(alive.sum(axis=1).astype(np.float32))
            tops.append(np.where(alive, ps, f32(0.0)).max(axis=1).astype(np.float32))
        h, v = f32(1.0) + (runs[0] + runs[1]), f32(1.0) + (runs[2] + runs[3])
        mx = np.maximum(np.maximum(tops[0], tops[1]), np.maximum(tops[2], tops[3]))
        own = f32(1.0) - self._ss32(STAR_PROBE_F0, STAR_PROBE_F1, mx / np.maximum(peak_all[r, c], f32(1e-12)))
        line = own * self._ss32(float(span), float(2 * int(span)), np.maximum(h, v))
        area[r, c] = np.maximum(a_eff[r, c], own * f32(0.78539816) * h * v)
        line_factor[r, c] = f32(1.0) - line
        return area, line_factor

    def star_plan(self, st, sp: StarfieldParams):
        """g_faldStarWeightSource (S1) + g_faldStarPlanSource (S2), float32: the tapered protection field, the zone
        weights, the target and the fields the pixels read (starfield.py module docstring, items 6-9)."""
        peak = st["peak"]
        gate = st["gate"]            # G, the zone gate (starStat.y): carry / peak field / own-zone gate follow it
        near = np.zeros_like(st["solid"], dtype=np.float32)             # S1: max over d <= reach + 1 of solid x k(d)
        for d in range(int(sp.reach) + 2):
            k = f32(min(max((int(sp.reach) + 1 - d) * 0.5, 0.0), 1.0))
            near = np.maximum(near, (k * _box32(st["solid"], d, np.maximum)).astype(np.float32))
        w0 = (st["sparse"] * f32(sp.strength)).astype(np.float32)
        w = (w0 * (1.0 - star_smooth(sp.nb_lo, sp.nb_hi, near))).astype(np.float32)
        flank, equal = self.star_flank(peak, st["arg"], star_span(sp.area_hi))   # S1: the spill of a brighter neighbour's star
        # ... carries no weight in the target average; equal-peak partners (a flat-topped straddler) share one vote
        wt = np.where(flank, f32(0.0), w / (f32(1.0) + equal.astype(np.float32))).astype(np.float32)
        lp = np.log(np.maximum(peak, f32(1e-12))).astype(np.float32)
        wsum = _box32_tapered(wt, int(sp.even_reach))                   # S2: tapered window (E + 1 - d) / (E + 1)
        wlp = (wt * lp).astype(np.float32)                              # what S1 stores (starW.y)
        wl = _box32_tapered(wlp, int(sp.even_reach))
        mean = (wl / np.where(wsum > 0, wsum, f32(1.0))).astype(np.float32)
        std = np.zeros_like(mean)
        if sp.target_sigma > 0.0:                                       # the spread, summed ABOUT the mean (a second sweep)
            std = np.sqrt(np.maximum(self._box32_centred_var(wt, wlp, mean, int(sp.even_reach)) / np.where(wsum > 0, wsum, f32(1.0)),
                                     f32(0.0))).astype(np.float32)
        target = (np.exp(mean + f32(sp.target_sigma) * std) * f32(sp.target_gain)).astype(np.float32)
        target = np.maximum(target, f32(sp.keep_nits))                 # the absolute floor (before the cap / white clamp)
        if sp.cap_nits > 0.0:
            target = np.minimum(target, f32(sp.cap_nits))
        target = np.minimum(target, f32(self.white))
        target = np.where(wsum > 0, target, peak).astype(np.float32)
        s3 = _box32(st["sparse"], 1, np.add); n3 = _box32(gate, 1, np.add)
        # below G = 1 a zone takes its 3x3 neighbours' G-weighted mean w0 x its own non-protection (sparse > 0 only where
        # G > 0), blended by G; the protection itself is NOT in this field: it is interpolated on its own (near) per pixel
        carry = (s3 * f32(sp.strength) / np.maximum(n3, f32(1.0)) * (1.0 - star_smooth(sp.nb_lo, sp.nb_hi, st["solid"]))).astype(np.float32)
        full = gate >= f32(1.0)                                        # an explicit branch: lerp(a, b, 1) need not be b
        w_field = np.where(full, w0, carry + gate * (w0 - carry)).astype(np.float32)
        ln_t = np.log(np.maximum(np.where(target > 0, target, f32(self.white)), f32(1e-12))).astype(np.float32)
        ln_pk = np.where(full, lp, ln_t + gate * (lp - ln_t)).astype(np.float32)
        return {"w": w, "w0": w0, "wt": wt, "flank": flank, "near": near, "target": target, "w_field": w_field, "ln_t": ln_t,
                "ln_pk": ln_pk, "gate": gate, "spk": st["spk"],
                "ln_b": st["ln_b"]}     # plan (t15): w_field (= w0_field), ln_t, 0, ln_pk; plan2 (t18): ln_b, near, gate, w

    @staticmethod
    def _box32_centred_var(wt, wlp, mean, r):
        """S2's second sweep: sum over the tapered window of wt_n k (ln peak_n - mean)^2, ln peak_n = wlp_n / wt_n as the
        shader recovers it from starW; float32, the shader's loop order."""
        rows, cols = wt.shape
        lp_n = np.where(wt > 0, wlp / np.where(wt > 0, wt, f32(1.0)), f32(0.0)).astype(np.float32)
        pw, pl = np.pad(wt, r, mode="constant"), np.pad(lp_n, r, mode="constant")
        out = np.zeros_like(wt, dtype=np.float32)
        for dy in range(-r, r + 1):
            for dx in range(-r, r + 1):
                k = f32(r + 1 - max(abs(dx), abs(dy))) / f32(r + 1)
                d = (pl[r + dy: r + dy + rows, r + dx: r + dx + cols] - mean).astype(np.float32)
                out = (out + pw[r + dy: r + dy + rows, r + dx: r + dx + cols] * k * d * d).astype(np.float32)
        return out

    def star_flank(self, peak, arg, span):
        """S1's flank flag (starfield.py docstring item 7): the zone's brightest pixel within STAR_FLANK_PX of the edge /
        corner shared with a neighbour of LARGER peak whose own brightest pixel lies within ``span`` px (CB word 87 starSpan)
        of that edge (and, along the edge, within span px of this zone's); + the number of neighbours that fulfil the same
        geometry with an EQUAL peak."""
        zw_grid = np.broadcast_to(self.zw[None, :], peak.shape)
        zh_grid = np.broadcast_to(self.zh[:, None], peak.shape)
        ly, lx = np.divmod(arg, zw_grid)
        rows, cols = peak.shape
        pad = lambda a: np.pad(a, 1, mode="constant")
        pp, px, py = pad(peak), pad(lx), pad(ly)
        pzw, pzh = pad(zw_grid), pad(zh_grid)
        flank = np.zeros((rows, cols), dtype=bool)
        equal = np.zeros((rows, cols), dtype=int)
        for dy in (-1, 0, 1):
            for dx in (-1, 0, 1):
                if dx == 0 and dy == 0:
                    continue
                sl = (slice(1 + dy, 1 + dy + rows), slice(1 + dx, 1 + dx + cols))
                ok = (pp[sl] >= peak) & (pp[sl] > 0)                     # larger = flank, equal = a partner sharing the vote
                nx, ny = px[sl], py[sl]
                nzw, nzh = pzw[sl], pzh[sl]
                if dx == 1:
                    ok &= (lx >= zw_grid - STAR_FLANK_PX) & (nx < span)
                elif dx == -1:
                    ok &= (lx < STAR_FLANK_PX) & (nx >= nzw - span)
                else:
                    ok &= np.abs(lx - nx) <= span
                if dy == 1:
                    ok &= (ly >= zh_grid - STAR_FLANK_PX) & (ny < span)
                elif dy == -1:
                    ok &= (ly < STAR_FLANK_PX) & (ny >= nzh - span)
                else:
                    ok &= np.abs(ly - ny) <= span
                flank |= ok & (pp[sl] > peak)
                equal += (ok & (pp[sl] == peak)).astype(int)
        return flank, equal

    def balance(self, img, plan, sp: StarfieldParams):
        """HLSL Balance for every lattice pixel (the per-pixel formula of the starfield.py docstring): (balanced
        (3, H, W), scale (H, W)); untouched pixels keep scale exactly 1 (the HLSL returns ``img`` itself there)."""
        own = np.zeros((self.H, self.W), dtype=np.float32)              # the own-zone gate: a nearest-zone Load of G
        own[self.oy: self.oy + self.latH, self.ox: self.ox + self.latW] = \
            np.repeat(np.repeat(plan["gate"], self.zh, axis=0), self.zw, axis=1)
        # the protection is interpolated on its own and applied per pixel
        w_px = own * self.sample_zone(plan["w_field"]) * (1.0 - star_smooth(sp.nb_lo, sp.nb_hi, self.sample_zone(plan["near"])))
        ln_t = self.sample_zone(plan["ln_t"])
        m = img.max(axis=0)
        live = (own > 0.0) & (w_px > 0.0) & (m > 0.0) & self.in_lattice
        safe = np.maximum(m, 1e-12)
        t_px = np.exp(ln_t)
        b_px = np.exp(self.sample_zone(plan["ln_b"]))                      # >= 1e-12: a black sky gates fully open
        span_px = np.exp(self.sample_zone(plan["ln_pk"])) - b_px
        # the pull threshold T': the target while it is well above the background, the bottom of the speck band as it
        # nears / undercuts it; out(m) = m up to T', m^(1 - a) T'^a above: monotone in m, the sky is never reached
        gate = star_smooth(STAR_GATE_LO, STAR_GATE_HI, t_px / b_px)
        t_floor = b_px + STAR_SPECK_LO * np.maximum(span_px, 0.0)
        ln_floor = np.log(np.maximum(t_px, t_floor))
        ln_tp = ln_floor + gate * (ln_t - ln_floor)                      # HLSL lerp
        above = m > np.exp(ln_tp)
        shown = np.minimum(safe, self.white)                               # the pull starts from what the panel SHOWS
        pulled = np.exp(np.log(shown) + w_px * float(sp.even) * (ln_tp - np.log(shown)))
        # never below the (interpolated) zone background, never above the pixel itself
        pulled = np.maximum(pulled, np.minimum(b_px, safe))
        out_m = np.where(above, pulled, safe)                              # at / below T': untouched (nothing is lifted)
        acts = live & above & (out_m < safe * (1.0 - STAR_PULL_EPS))
        scale = np.where(acts, out_m / safe, 1.0)
        return np.where(acts[None], img * scale[None], img), scale

    # ---- PanelNits / PanelNitsToScRGB
    def panel_nits(self, scrgb):          # (H, W, 3) -> (3, H, W)
        if self.transfer == 1:
            code = srgb_oetf(scrgb.astype(np.float64))
            n = self.white * np.power(np.maximum(code, 0.0), self.gamma)
        else:
            n = np.maximum(scrgb.astype(np.float64) @ BT709_TO_BT2020.T, 0.0) * 80.0
        return np.ascontiguousarray(n.transpose(2, 0, 1))

    def nits_to_scrgb(self, nits):        # (3, H, W) -> (H, W, 3)
        n = nits.transpose(1, 2, 0)
        if self.transfer == 1:
            code = np.power(np.clip(n / self.white, 0.0, 1.0), 1.0 / self.gamma)
            return srgb_eotf(code)
        return (n / 80.0) @ BT2020_TO_BT709.T

    def nits_to_scrgb32(self, nits):
        n = nits.transpose(1, 2, 0).astype(np.float32)
        if self.transfer == 1:
            code = np.power(np.clip(n / f32(self.white), 0, 1), f32(1.0) / f32(self.gamma)).astype(np.float32)
            return np.where(code <= f32(0.04045), code / f32(12.92), np.power((code + f32(0.055)) / f32(1.055), f32(2.4))).astype(np.float32)
        return ((n / f32(80.0)) @ BT2020_TO_BT709.T.astype(np.float32)).astype(np.float32)

    # ---- DriveOf (curve LUT, linear filtering; the device's sub-texel fraction when subtexel_bits is set)
    def drive_of(self, stat):
        o = self.o
        N = o["curveN"]; lmin = float(o["curveLogMin"]); lmax = float(o["curveLogMax"])
        stat32 = stat.astype(np.float32)
        u = np.clip((np.log(np.maximum(stat32, f32(1e-3))) - f32(lmin)) / f32(lmax - lmin), 0, 1).astype(np.float64)
        if self.subtexel_bits:
            # the texel coordinate as the device forms it: the HLSL's float32 uv = (u (N - 1) + 0.5) / N, then N uv - 0.5
            # — where WARP truncates, a fraction a float64 u (N - 1) puts just below k / 256 is k / 256 on the device
            u32 = u.astype(np.float32)
            x = (((u32 * f32(N - 1)).astype(np.float32) + f32(0.5)) / f32(N)).astype(np.float32).astype(np.float64) * N - 0.5
        else:
            x = u * (N - 1)
        i0 = np.clip(np.floor(x).astype(int), 0, N - 1); i1 = np.minimum(i0 + 1, N - 1)
        fr = self._subtexel(x - i0, self.curve_trunc)
        d = o["curve"][i0] * (1 - fr) + o["curve"][i1] * fr
        return np.where(stat32 < f32(self.floor), 0.0, d).astype(np.float32)

    # ---- the zone statistic -> drive (both the stat pass and the starfield's S0 `solid`)
    def _zone_drive_from_sums(self, peak, total, n, lsum=None):
        if self.statKind != 1:
            stat = np.minimum(peak, total / f32(self.area0)).astype(np.float32)
            return self.drive_of(stat), stat
        m = np.exp(lsum / n).astype(np.float32)
        w = (m / (self.ctxM0 + m)).astype(np.float32)
        gam = (self.ctxGLit + (f32(1.0) - self.ctxGLit) * (f32(1.0) - w)).astype(np.float32)
        frac = np.minimum(f32(1.0), total / np.maximum(f32(self.area0) * peak, f32(1e-9))).astype(np.float32)
        stat = np.where(peak > 0, peak * np.power(frac, gam), f32(0.0)).astype(np.float32)
        fl = np.where(peak > 0, self.ctxFloor * (f32(1.0) - w) * self.drive_of(peak), f32(0.0)).astype(np.float32)
        return np.maximum(self.drive_of(stat), fl).astype(np.float32), stat

    def zone_drive(self, blocks, peak, total):
        """Drive per zone from the zone's pixels ``blocks`` (rows, ch, cols, cw; brightest channel capped at white), its
        lit peak and lit sum: kind 0 = drive_of(min(peak, total / A0)); kind 1 (P10, FLD5) = the context statistic
        (geometric mean of max(s, eps) over ALL the zone's pixels -> w, gamma; black-only floor in drive space).
        Returns (drive, stat)."""
        if self.statKind != 1:
            return self._zone_drive_from_sums(peak, total, f32(blocks.shape[1] * blocks.shape[3]))
        n = f32(blocks.shape[1] * blocks.shape[3])
        lsum = np.log(np.maximum(blocks, self.ctxEps)).astype(np.float32).sum(axis=(1, 3), dtype=np.float32)
        return self._zone_drive_from_sums(peak, total, n, lsum)

    # ---- CS stat (lattice cells only; pixels outside the frame do not count)
    def stat_drive(self, img):
        s = np.minimum(img.max(axis=0), self.white)
        s = s[self.oy: self.oy + self.latH, self.ox: self.ox + self.latW]
        if not self.fractional:
            blocks = s.reshape(self.rows, self.ch, self.cols, self.cw)
            lit = blocks > self.floor
            m = np.where(lit, blocks, 0.0).max(axis=(1, 3))
            tot = np.where(lit, blocks, 0.0).astype(np.float32).sum(axis=(1, 3), dtype=np.float32)
            return self.zone_drive(blocks, m, tot)
        m = np.zeros((self.rows, self.cols), dtype=np.float32)
        tot = np.zeros((self.rows, self.cols), dtype=np.float32)
        lsum = np.zeros((self.rows, self.cols), dtype=np.float32) if self.statKind == 1 else None
        n = (self.zh[:, None] * self.zw[None, :]).astype(np.float32)
        for r in range(self.rows):
            y0, y1 = self.y_edges[r], self.y_edges[r + 1]
            for c in range(self.cols):
                x0, x1 = self.x_edges[c], self.x_edges[c + 1]
                blk = s[y0:y1, x0:x1]
                lit = blk > self.floor
                if np.any(lit):
                    m[r, c] = float(np.where(lit, blk, 0.0).max())
                    tot[r, c] = float(np.where(lit, blk, 0.0).astype(np.float32).sum(dtype=np.float32))
                if lsum is not None:
                    lsum[r, c] = float(np.log(np.maximum(blk, self.ctxEps)).astype(np.float32).sum(dtype=np.float32))
        return self._zone_drive_from_sums(m, tot, n, lsum)

    # ---- CS stat, the boost part (u1): per zone, LIT-or-DIM / LIT-or-MEAN on the pixel's brightest channel (NOT capped
    # at white). Rule 1 sums pow(mc, gamma) over the pixels with mc > 0 in the shader's order (zone_pow_sum).
    def stat_active(self, img):
        mc = img.max(axis=0)[self.oy: self.oy + self.latH, self.ox: self.ox + self.latW].astype(np.float32)
        if not self.fractional:
            blocks = mc.reshape(self.rows, self.ch, self.cols, self.cw)
            n = f32(self.cw * self.ch)
            lit_f = (blocks > self.litNits).sum(axis=(1, 3)).astype(np.float32) / n
            if self.boostRule == 1:
                return (lit_f > self.litFrac) | (self.zone_pow_sum(blocks) / n >= self.meanThresh)
            dim_f = (blocks > self.dimNits).sum(axis=(1, 3)).astype(np.float32) / n
            return (lit_f > self.litFrac) | (dim_f > self.dimFrac)
        active = np.zeros((self.rows, self.cols), dtype=bool)
        for r in range(self.rows):
            y0, y1 = self.y_edges[r], self.y_edges[r + 1]
            for c in range(self.cols):
                x0, x1 = self.x_edges[c], self.x_edges[c + 1]
                blk = mc[y0:y1, x0:x1]
                n = f32(blk.size)
                lit_f = f32((blk > self.litNits).sum()) / n
                if self.boostRule == 1:
                    vals = self._pow32(blk.reshape(1, 1, -1))
                    pw = self.zone_sweep_sum(vals)[0, 0]
                    active[r, c] = bool((lit_f > self.litFrac) or (pw / n >= self.meanThresh))
                else:
                    dim_f = f32((blk > self.dimNits).sum()) / n
                    active[r, c] = bool((lit_f > self.litFrac) or (dim_f > self.dimFrac))
        return active

    def zone_pow_sum(self, blocks):
        """(rows, cols) float32: per zone the shader's sum of pow(mc, meanGamma) over its pixels with mc > 0, in the
        shader's order (:meth:`zone_sweep_sum`)."""
        npx = self.cw * self.ch
        return self.zone_sweep_sum(self._pow32(blocks.transpose(0, 2, 1, 3).reshape(self.rows, self.cols, npx)))

    def _pow32(self, v):
        """HLSL (mc > 0) ? exp(gamma * log(mc)) : 0, float32."""
        pos = v > 0
        return np.where(pos, np.exp(self.meanGamma * np.log(np.where(pos, v, f32(1)), dtype=np.float32), dtype=np.float32), f32(0)).astype(np.float32)

    def zone_sweep_sum(self, vals):
        """(rows, cols) float32: per zone the sum of ``vals`` (rows, cols, cellW * cellH; the zone's pixels row-major k) in
        the zone sweeps' order (fald_shader.h above ZoneSlices, work guide C14). The pixels are cut into slices of
        ZONE_SLICE_PX, one 256-thread group each: thread t adds k = slice start + t, + 256, ... into a float32 partial,
        then the 128 / 64 / ... / 1 tree. A zone of one slice ends there (the order before C14). With more slices the
        combine group's thread t adds the slice partials t, t + 256, ... in order, then the same tree."""
        npx = vals.shape[-1]
        nsl = (npx + ZONE_SLICE_PX - 1) // ZONE_SLICE_PX
        slices = np.zeros((self.rows, self.cols, nsl), dtype=np.float32)
        for s in range(nsl):
            slices[:, :, s] = self._group_sum(vals[:, :, s * ZONE_SLICE_PX: (s + 1) * ZONE_SLICE_PX])
        return slices[:, :, 0] if nsl == 1 else self._group_sum(slices)

    @staticmethod
    def _group_sum(vals):
        """One 256-thread group's float32 sum of vals[..., i] (i ascending): thread t adds i = t, t + 256, ..., then the
        128 / 64 / ... / 1 tree (the zone sweeps' order in fald_shader.h)."""
        part = np.zeros(vals.shape[:-1] + (256,), dtype=np.float32)
        for j in range(0, vals.shape[-1], 256):              # thread t adds its element t + j, ascending j
            seg = vals[..., j: j + 256]
            part[..., : seg.shape[-1]] += seg
        stride = 128
        while stride > 0:
            part[..., :stride] += part[..., stride: 2 * stride]
            stride >>= 1
        return part[..., 0]

    # ---- CS boost (pass 1a): zone count -> staircase. (boost float32, count, flags); (None, -1, None) without a LUT
    def frame_boost(self, img):
        if not self.boostN:
            return None, -1, None
        active = self.stat_active(img)
        count = int(active.sum())
        return boost_of_count(self.o, count), count, active

    # ---- CS conv (zero outside the lattice), kernel chosen by the sub-offset
    def conv(self, d, K):
        S = self.sub
        out = np.zeros((self.rows * S, self.cols * S), dtype=np.float64)
        for oy in range(S):
            for ox in range(S):
                out[oy::S, ox::S] = convolve2d(d.astype(np.float64), K[oy, ox].astype(np.float64), mode="same", boundary="fill")
        return out.astype(np.float32)

    # ---- gain + blur
    def gain(self, bT, bE):
        t = bT.astype(np.float64) / np.maximum(self.flatT, 1e-6)
        e = bE.astype(np.float64) / np.maximum(self.flatE, 1e-6)
        t = np.maximum(t, 0.0)
        g = np.clip(e / np.maximum(t, 1e-9), self.gmin, self.gmax)
        w = smoothstep(self.fadeLo, self.fadeHi, e)
        raw = 1.0 + (g - 1.0) * w
        return raw.astype(np.float32), self.blur(raw).astype(np.float32)

    def ceil_est(self, bE):
        """C15: the gain pass's second channel (the flat-normalised B_est the soft knee's CEILING reads), low-passed by the
        same separable blur as the gain (the shader blurs gainTex .xy together)."""
        e = bE.astype(np.float64) / np.maximum(self.flatE, 1e-6)
        return self.blur(e.astype(np.float32).astype(np.float64)).astype(np.float32)

    def blur(self, g):
        if self.sigma <= 0:
            return g
        R = int(np.ceil(3.0 * np.float32(self.sigma)))
        k = np.exp(-0.5 * np.arange(-R, R + 1) ** 2 / (self.sigma * self.sigma)); k /= k.sum()
        gp = np.pad(g, ((0, 0), (R, R)), mode="edge")
        h = sum(k[i] * gp[:, i: i + g.shape[1]] for i in range(2 * R + 1))
        hp = np.pad(h, ((R, R), (0, 0)), mode="edge")
        return sum(k[i] * hp[i: i + g.shape[0]] for i in range(2 * R + 1))

    # ---- Correct (both pedestal modes; C10/C11 one-scale ceiling rule)
    def correct(self, img, bT, bE, gain, bEc=None):
        """HLSL Correct; ``bEc`` = the pixel's sampled ceiling estimate (gainTex .y, C15) — None = the per-pixel ``bE``
        (the rule before C15, kept for offline A/B only)."""
        W = self.white
        bEc = bE if bEc is None else bEc
        maxc = img.max(axis=0)
        s = np.minimum(maxc, W)
        bT = np.maximum(bT, 0.0)
        wbest = smoothstep(self.fadeLo, self.fadeHi, bE)
        wfade = wbest
        if self.lumHi > self.lumLo:
            wlum = smoothstep(self.lumLo, self.lumHi, maxc)
            gain = 1.0 + (gain - 1.0) * wlum
            wfade = wfade * wlum
        drive = self.drive_of(s).astype(np.float64)
        # PedestalAdjust mode 0
        pedRef = W * drive * self.tmin
        ped = W * bT * self.tmin
        delta = pedRef - ped                          # same on all channels
        f = np.ones_like(delta)
        neg = delta < 0
        for c in range(3):
            f = np.where(neg, np.minimum(f, img[c] / np.where(neg, -delta, 1.0)), f)
        if self.pedMode != 1:
            term = (delta * f * wfade)[None]          # PedestalTerm mode 0
        else:
            term = self.pedestal_term_channel(img, drive, bT, wbest, wfade, maxc, delta * f)
        u = img + term
        m = u.max(axis=0)
        cap = W * np.maximum(bEc, 1e-9)
        C = np.minimum(W, cap / KNEE_CAP_TRUST) if KNEE_CAP_TRUST > 0 else np.full_like(cap, W)
        a = m * gain
        t = np.maximum(a / C - KNEE_START, 0.0) / (1.0 - KNEE_START)
        K = np.where(a > KNEE_START * C, C * (KNEE_START + (1.0 - KNEE_START) * t / (1.0 + t)), a)
        ge = np.where((gain > 1.0) & (m > 1e-9), np.maximum(m, K) / np.where(m > 1e-9, m, 1.0), gain)
        return np.maximum(u * ge[None], 0.0), wfade

    def pedestal_term_channel(self, img, drive, bT, wbest, wfade, maxc, a0):
        """HLSL PedestalTerm mode 1 (pedMode 1, the UI's PEDESTAL COLOUR): ``a0`` = PedestalAdjust mode 0 (the white rule,
        common factor: (h, w), the same on all channels), a1 = PedestalAdjust mode 1 (tminV = tmin * the leak colour, each
        channel floored at -img on its own); the white part keeps the correction's fade ``wfade``, the COLOUR part a1 - a0
        runs at chromaGain under the B_est fade ``wbest`` x smoothstep(chromaLo, chromaHi, maxc) (when chromaHi > chromaLo).
        Returns (3, h, w)."""
        W = self.white
        tv = self.tminRGB[:, None, None]
        delta1 = W * drive[None] * tv - W * bT[None] * tv          # pedRef - ped, per channel (HLSL order)
        a1 = np.maximum(delta1, -img)
        wchroma = wbest
        if self.chromaHi > self.chromaLo:
            wchroma = wchroma * smoothstep(self.chromaLo, self.chromaHi, maxc)
        a0v = a0[None]
        return a0v * wfade[None] + (a1 - a0v) * self.chromaGain * wchroma[None]

    def fields(self, drive_true, drive_est=None, boost=None):
        """``boost``: the round's LED boost (float32) — multiplies B_true only, as the conv pass does when the file
        has a LUT (``None`` = no LUT: no multiply at all; the flat-lattice fields are always built without it)."""
        d_est = drive_true if drive_est is None else drive_est
        bT = self.conv(drive_true, self.o["kTrue"])
        if boost is not None:
            bT = (bT * f32(boost)).astype(np.float32)
        return bT, self.conv(d_est, self.o["kEst"])

    def sampled(self, bT, bE, gainB):
        sT = self.sample(bT.astype(np.float64)) / np.maximum(self.sample(self.flatT.astype(np.float64)), 1e-6)
        sE = self.sample(bE.astype(np.float64)) / np.maximum(self.sample(self.flatE.astype(np.float64)), 1e-6)
        g = self.sample(gainB.astype(np.float64))
        return sT, sE, g

    def run(self, frame_scrgb, fp16_out=True, temporal=None, star: Optional[StarfieldParams] = None, refreshes: int = 1,
            new_content: bool = True):
        """One frame of FaldRunPasses. ``temporal``: a GpuDriveState carried across calls (pass 1b after each stat
        round; the state commits after round 1 — the CopyResource in the C++), or a GpuPanelDriveState (mode 3: pass 1c
        once before round 0 with ``refreshes`` = the panel refreshes elapsed since the previous frame was first shown;
        both rounds read the same maps; the commit stores round 1's instantaneous drives as the next frame's target;
        ``new_content`` = FaldRunPasses' newContent, False for a settle-hold re-run of the same desktop — see
        :meth:`GpuPanelDriveState.commit`).
        ``star``: starfield balancing settings
        (None = the option off: no star pass runs and nothing below changes) — the zone fields come from the SOURCE
        frame and every later step works on Balance(source)."""
        img = self.panel_nits(frame_scrgb)
        star_out = None
        if star is not None:
            sp = clamp_star(star)
            src = img
            st = self.star_stat(src, sp)
            plan = self.star_plan(st, sp)
            img, scale = self.balance(src, plan, sp)
            star_out = {"src": src, "stat": st, "plan": plan, "scale": scale, "params": sp}
        if temporal is not None and hasattr(temporal, "advance"):
            temporal.advance(refreshes)                               # pass 1c (mode 3): needs nothing of this frame
        d0, st0 = self.stat_drive(img)
        boost0, zones0, active0 = self.frame_boost(img)               # round 0: the source frame
        dT0, dE0 = temporal.pair(d0) if temporal is not None else (d0, d0)
        bT0, bE0 = self.fields(dT0, dE0, boost0)
        _, gB0 = self.gain(bT0, bE0)
        sT, sE, g = self.sampled(bT0, bE0, gB0)
        gc = self.sample(self.ceil_est(bE0).astype(np.float64)) if self.c15 else None
        cor0, _ = self.correct(img, sT, sE, g, gc)
        d1, st1 = self.stat_drive(cor0)
        boost1, zones1, active1 = self.frame_boost(cor0)              # round 1: the corrected frame the panel receives
        dT1, dE1 = temporal.pair(d1) if temporal is not None else (d1, d1)
        bT1, bE1 = self.fields(dT1, dE1, boost1)
        graw1, gB1 = self.gain(bT1, bE1)
        sT, sE, g = self.sampled(bT1, bE1, gB1)
        cB1 = self.ceil_est(bE1)
        gc = self.sample(cB1.astype(np.float64)) if self.c15 else None
        req, wfade = self.correct(img, sT, sE, g, gc)
        if temporal is not None:
            commit_temporal(temporal, d1, new_content)
        if fp16_out:
            # float32 encode (HLSL) then float->half TRUNCATION: matches the real GPU dump 98.4 % bit-for-bit (round-to-nearest 56 %)
            out = self.nits_to_scrgb32(req)
            out = trunc_half(out)
        else:
            out = self.nits_to_scrgb(req)
        out = np.where(self.in_lattice[..., None], out, frame_scrgb.astype(out.dtype))   # pass-through outside the lattice
        out_nits = self.panel_nits(out.astype(np.float64))
        return {"img": img, "drive0": d0, "drive1": d1, "drive_true": dT1, "drive_est": dE1, "stat1": st1, "bT": bT1, "bE": bE1,
                "gain_raw": graw1, "gain": gB1, "req": req, "out": out, "out_nits": out_nits, "px_gain": g, "px_bT": sT,
                "px_bE": sE, "wfade": wfade,
                # C15: the ceiling estimate on the fine grid (fald_gain_fine.rg32f .y) and as the pixel pass samples it
                "ceil_est": cB1, "px_bEc": gc if gc is not None else sE,
                # black-frame LED boost per round (fald_dump.txt boost_r0/r1, active_zones_r0/r1, fald_active[_r0].f32)
                "boost0": 1.0 if boost0 is None else float(boost0), "boost1": 1.0 if boost1 is None else float(boost1),
                "zones0": zones0, "zones1": zones1, "active0": active0, "active1": active1,
                # starfield balancing: None when off; else the source image ("img" above is then the BALANCED one), the
                # star statistic / plan zone fields (fald_star_stat / _bg / _w / _plan / _plan2.f32) and the per-pixel scale
                "star": star_out}
