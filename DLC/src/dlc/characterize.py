"""Display + instrument **characterization** — the run that PRODUCES the DIP.

A characterize pass *learns how this panel and this meter behave together*; it is
**not a calibration** (nothing is built, nothing is applied). Its sole product is a
:class:`~dlc.dip.DisplayInstrumentProfile` (DIP) — the measured model that lets the
adaptive measure loop (:mod:`dlc.measure_loop`) replace its ungrounded constants
(``confirm_reads`` / ``max_repeats`` / ``settle_seconds`` / ``repeat_threshold`` /
``neutral_interval`` / ``drift_threshold``) with values the hardware demonstrated, and
to drive an intelligent per-patch read policy: a single adaptive-integration read by
default (as professional tools do), escalating only where the *measured* noise model
says SNR needs it.

It measures three axes (see :class:`~dlc.dip.DisplayInstrumentProfile`):

* **instrument** — back-to-back reads of a *held* stimulus at several luminances give
  the read-to-read repeatability σ as a function of luminance (the ``noise_model``),
  the noise floor (the luminance below which a single read is noise-dominated), and the
  practical per-read wall-time floor.
* **display** — a forced colour transition sampled until stable gives the step-response
  settle time (bright + dark, which differ on a local-dimming mini-LED), plus the
  native white / black / primaries.
* **drift** — the responsive warm-up reads-to-settle, the *discovered* (never assumed)
  cold channel, the **thermal regime** (``convergent`` warms to a steady temperature, SDR;
  ``fluctuating`` never settles and must be calibrated by maintaining a consistent thermal
  load, HDR; ``warming`` still climbing — classified from net-vs-gross drift, not assumed),
  and the post-warm creep rate → recommended ``neutral_interval`` / ``drift_threshold`` for
  the measure loop's interleaved drift reference.

**Load-bearing design rule (owner directive):** there is **no fixed cap** anywhere a
panel could legitimately need more reads. A warm-up or settle that won't converge
within a generous *observation* bound is **FLAGGED for the LLM** (``needs_adjudication``
+ a note), never silently truncated — "the scripting exists to inform the reader." The
σ-estimation sample size (``noise_reads``) is the one deliberate fixed count, and it is
a statistical sample to *estimate* the noise, not a cap on a calibration read.

**Numpy-free on purpose** (reuses pure-stdlib :mod:`dlc.drift` / :mod:`dlc.metrics` /
:mod:`dlc.engine.patches` and the measure loop's own warm-up), so importing it is light
and it runs in tests against a :class:`~dlc.measure_loop.SyntheticPanel` with an
injected clock — no display, no meter. The display/meter is the single
:data:`~dlc.measure_loop.MeasureFn` seam.
"""

from __future__ import annotations

import math
import time
from dataclasses import dataclass, field, replace
from pathlib import Path
from typing import Any, Callable, Optional, Sequence

from .dip import DisplayInstrumentProfile, NoiseBand
from .drift import CHANNELS, Channel, normalized_channels
from .engine.patches import Transfer, to_signal
from .events import EventWriter
from .measure_loop import (
    MeasureFn,
    MeasureLoopConfig,
    MeasurePatch,
    Reading,
    _Loop,
    _NdjsonWriter,
    _now,
)
from .metrics import delta_e2000, xyz_to_lab

__all__ = ["CharacterizeConfig", "CharacterizeResult", "run_characterization",
           "sustained_peak_from_hold"]

# A monotonic wall-clock seam (seconds). Real runs use ``time.monotonic``; tests inject
# a deterministic fake so settle / creep timing is reproducible without sleeping.
Clock = Callable[[], float]


@dataclass(frozen=True)
class CharacterizeConfig:
    """Knobs for the characterization pass. Defaults favour *correctness over speed*
    (this runs once, rarely) while staying honest about the one deliberate fixed count
    (``noise_reads`` — a σ-estimation sample, not a per-patch read cap)."""

    # -- instrument (noise vs luminance) ---------------------------------
    noise_levels: tuple[float, ...] = (1.0, 0.5, 0.18, 0.05)
    #   signal levels (code-value fractions) to estimate read-to-read σ at; descending
    #   so the brightest band lands first and anchors ΔE for the rest.
    noise_reads: int = 20               # σ-estimation sample per level (a statistical sample, NOT a cap)
    settle_discard: int = 1             # reads discarded right after a level change (one settle read)
    black_reads: int = 6                # native-black sample (low light → modest sample)
    primary_reads: int = 3              # per-primary reads (R/G/B full) for native chromaticities

    # -- display (step-response settle) ----------------------------------
    settle_levels: dict[str, float] = field(default_factory=lambda: {"bright": 1.0, "dark": 0.05})
    settle_threshold_de: float = 0.15   # consecutive-read ΔE that counts as "stable"
    settle_required: int = 3            # consecutive in-tolerance reads ⇒ settled
    settle_observe_reads: int = 40      # generous bound; exceeding it FLAGS (never a silent cap)

    # -- drift: responsive warm-up + thermal-regime characterization -----
    warmup_observe_reads: int = 60      # responsive warm-up bound; exceeding it FLAGS (never a silent cap)
    warmup_settle_threshold: float = 0.003   # channel-balance Δ for the responsive warm-up (normalized space)
    # thermal regime — the CLOSED-LOOP controller (dlc.thermal): drive diverse golden-ratio
    # content scaled to a higher luminance to inject heat, glide back to operating load, and
    # classify convergent / fluctuating / warming from the net-vs-gross of the warm-in drift.
    # ``warmup_max_minutes`` is retained only as the run/skip toggle (0 ⇒ skip thermal); the real
    # observation bound is ``thermal_max_blocks``. The other ``warmup_*`` / ``fluctuation_ratio``
    # below are legacy (the old static-hold phase) — kept so the ``--char-*`` CLI mapping is stable.
    warmup_max_minutes: float = 30.0         # >0 ⇒ run the thermal phase; 0 ⇒ skip it
    thermal_load_reads_per_block: int = 12   # scaled-content reads per block (the heat per block)
    thermal_ref_reads: int = 5               # neutral-sensor reads per block (warm-in + noise self-cal)
    thermal_window_blocks: int = 5           # sliding window for the net/gross convergence judgement
    thermal_max_blocks: int = 240            # block observation bound; exceeding it FLAGS (never a cap)
    thermal_k_start: float = 1.6             # SOAK luminance scale while warm-in is still measured
    thermal_allow_soak: bool = True          # False: observe the warm-in at the content's own level, inject no heat
    warmup_stable_de_per_min: float = 0.15   # (legacy) windowed creep below this ⇒ thermally stable
    warmup_window_reads: int = 8             # (legacy) sliding window for the creep rate
    warmup_stable_windows: int = 3           # (legacy) consecutive in-tolerance windows ⇒ stable
    warmup_max_reads: int = 5000             # (legacy) runaway backstop for the static-hold phase
    fluctuation_ratio: float = 0.35          # (legacy) net/gross below this ⇒ fluctuating
    creep_reads: int = 12               # post-warm reference reads to estimate residual creep
    creep_dwell_s: float = 0.0          # optional extra dwell between creep reads (real runs: spread the window)

    # -- display: EOTF + luminance-dependent white sweep (HDR-focused, additive) --
    eotf_levels: tuple[float, ...] = (0.1, 0.2, 0.3, 0.4, 0.5, 0.65, 0.8, 0.9, 1.0)
    #   full-field grey signal fractions (code-value) to sweep for the measured EOTF + white-vs-lum
    eotf_reads: int = 3                 # reads averaged per EOTF level (0 ⇒ skip the sweep)

    # -- framing ----------------------------------------------------------
    read_tolerance_de: float = 0.2      # the calibration read tolerance the floor / interval are framed around
    abnormal_white_sigma_de: float = 0.5  # white σ above this ⇒ FLAG (meter/correction trouble)


# The thermal phase of a panel that may not be soaked is an observation, and light on such a panel
# is wear: it watches this many blocks at most (about a quarter of an hour of reads) and reports
# what it saw. A backlit panel keeps the long bound, which only ever flags.
NO_SOAK_THERMAL_MAX_BLOCKS = 24


def config_for_panel(cfg: Optional[CharacterizeConfig], policy: Any) -> Optional[CharacterizeConfig]:
    """``cfg`` as the panel's light source allows it (``policy``: a
    :class:`dlc.panel_emission.ThermalPolicy`). A panel that may be soaked gets ``cfg`` back
    untouched (``None`` stays ``None``: the defaults). One that may not (an emissive panel) has its
    thermal phase held at the content's own level: no heat injection, scale 1.0, a short
    observation."""
    if policy.allow_soak:
        return cfg
    base = cfg if cfg is not None else CharacterizeConfig()
    return replace(base, thermal_allow_soak=False, thermal_k_start=float(policy.k_start),
                   thermal_max_blocks=min(base.thermal_max_blocks, NO_SOAK_THERMAL_MAX_BLOCKS))


@dataclass
class CharacterizeResult:
    """The product of a characterization pass: the measured DIP (the caller stamps
    ``display`` / ``made`` / ``instrument`` / ``correction_file``), an LLM-facing
    ``digest``, and the honest flags (``needs_adjudication`` when the panel/meter
    behaved abnormally — surfaced for judgment, never silently swallowed)."""

    dip: DisplayInstrumentProfile
    digest: dict[str, Any] = field(default_factory=dict)
    flags: list[str] = field(default_factory=list)
    needs_adjudication: bool = False
    question: Optional[str] = None
    ndjson_path: Optional[str] = None


# ---------------------------------------------------------------------------
# Small stdlib stats (numpy-free)
# ---------------------------------------------------------------------------

def _mean(xs: Sequence[float]) -> float:
    return sum(xs) / len(xs)


def _pstd(xs: Sequence[float]) -> float:
    """Population standard deviation (read-to-read spread of a held stimulus)."""
    if len(xs) < 2:
        return 0.0
    m = _mean(xs)
    return math.sqrt(sum((x - m) ** 2 for x in xs) / len(xs))


def _median(xs: Sequence[float]) -> float:
    """Median (robust central estimate — used for the EOTF undershoot so a stray clipped
    level can't drag the summary)."""
    s = sorted(xs)
    n = len(s)
    if n == 0:
        return 0.0
    mid = n // 2
    return s[mid] if n % 2 else (s[mid - 1] + s[mid]) / 2.0


def _mean_xyz(reads: Sequence[tuple[float, float, float]]) -> tuple[float, float, float]:
    n = len(reads)
    return (sum(r[0] for r in reads) / n, sum(r[1] for r in reads) / n, sum(r[2] for r in reads) / n)


def _xy(xyz: Sequence[float]) -> tuple[float, float]:
    total = xyz[0] + xyz[1] + xyz[2]
    if total <= 0:
        return (0.0, 0.0)
    return (xyz[0] / total, xyz[1] / total)


def _sigma_de(reads: Sequence[tuple[float, float, float]],
              white: tuple[float, float, float]) -> float:
    """RMS perceptual (CIEDE2000) deviation of held-stimulus reads about their mean —
    the read-to-read repeatability σ the read policy averages against."""
    if len(reads) < 2:
        return 0.0
    mean = _mean_xyz(reads)
    anchor = white if white and white[1] > 0 else (mean[0] or 1.0, max(mean[1], 1e-6), mean[2] or 1.0)
    mean_lab = xyz_to_lab(mean, anchor)
    return math.sqrt(sum(delta_e2000(xyz_to_lab(r, anchor), mean_lab) ** 2 for r in reads) / len(reads))


def _noise_floor_nits(bands: Sequence[NoiseBand], tolerance_de: float,
                      black_nits: Optional[float]) -> Optional[float]:
    """The luminance below which a single read is noise-dominated: where the measured σ
    crosses ``tolerance_de``. Interpolates between bands (ascending nits). If every band
    is already within tolerance, nothing above black is noise-dominated → the floor is
    native black. If even the brightest band exceeds tolerance, the meter is noisy
    everywhere → the floor is that brightest band (and the pass flags it)."""
    if not bands:
        return None
    asc = sorted(bands, key=lambda b: b.nits)
    # All clean → floor at black (nothing above black is noise-dominated). Clamp at the dimmest
    # tested band so a raised black floor can never report a floor *above* a band we proved clean.
    if all(b.sigma_de <= tolerance_de for b in asc):
        return min(black_nits, asc[0].nits) if black_nits is not None else asc[0].nits
    # All noisy → floor at the brightest tested point.
    if all(b.sigma_de > tolerance_de for b in asc):
        return asc[-1].nits
    # Find the crossing: the dimmest band that is clean, interpolate down to its noisy
    # neighbour at the tolerance contour.
    for lo, hi in zip(asc, asc[1:]):
        if lo.sigma_de > tolerance_de >= hi.sigma_de:
            span = hi.sigma_de - lo.sigma_de
            if span == 0:
                return hi.nits
            f = (tolerance_de - lo.sigma_de) / span
            return lo.nits + f * (hi.nits - lo.nits)
    return asc[0].nits


# ---------------------------------------------------------------------------
# The sustained peak: where a held warm white ends up
# ---------------------------------------------------------------------------

# The held white needs this many reads before its tail says where the light holds.
SUSTAINED_MIN_READS = 9
# The last third of the hold against the third before it: a change beyond this (in %) means the
# light was still moving when the hold ended. Well under what a viewer sees (about 1.4 % at
# 100 nits and less above, docs/practical-thresholds.md), so "settled" errs on the strict side.
SUSTAINED_SETTLED_PCT = 0.5
# Thermal regimes in which the panel sits at its operating load when white is read.
_WARM_REGIMES = ("convergent", "fluctuating")


def sustained_peak_from_hold(reads: Sequence[tuple[float, float]], *,
                             thermal_regime: Optional[str]) -> dict[str, Any]:
    """The level a held full white ends at, from the reads the noise phase already takes.

    ``reads`` = ``(seconds since the white appeared, nits)`` in read order: the 20 back-to-back
    reads of the brightest noise level, taken straight after the thermal phase. That is the one
    place in a characterize run where a warm panel holds white for a while (about 17 s on the
    i1D3), so it shows what the brief ``native_white_nits`` cannot: how far the light sags under
    a held load (a backlight folding back, an OLED's limiter). Nothing is added to the run: no
    longer hold, no extra white. A panel that needs minutes to show its limit is not chased.

    ``nits`` is the mean of the last third of the hold, or ``None`` when the reads cannot carry
    it: fewer than ``SUSTAINED_MIN_READS``, or a panel that was not at its operating load
    (thermal phase skipped, or still warming at its bound). ``settled`` says whether the tail had
    stopped moving (``SUSTAINED_SETTLED_PCT``); an unsettled tail is still recorded, as the upper
    bound it is, and named in ``why``."""
    usable = [(float(t), float(y)) for t, y in reads if y is not None and y > 0 and math.isfinite(y)]
    out: dict[str, Any] = {"nits": None, "reads": len(usable), "hold_s": None, "first_nits": None,
                           "tail_nits": None, "tail_change_pct": None, "settled": None,
                           "thermal_regime": thermal_regime, "why": None}
    if usable:
        out["first_nits"] = round(usable[0][1], 4)
        out["hold_s"] = round(usable[-1][0], 2)
    if len(usable) < SUSTAINED_MIN_READS:
        out["why"] = (f"the held white has {len(usable)} usable reads; "
                      f"{SUSTAINED_MIN_READS} are needed to see where it holds")
        return out
    third = len(usable) // 3
    middle = _mean([y for _t, y in usable[-2 * third:-third]])
    tail = _mean([y for _t, y in usable[-third:]])
    change = (tail / middle - 1.0) * 100.0 if middle > 0 else 0.0
    out["tail_nits"] = round(tail, 4)
    out["tail_change_pct"] = round(change, 4)
    out["settled"] = abs(change) <= SUSTAINED_SETTLED_PCT
    if thermal_regime not in _WARM_REGIMES:
        out["why"] = ("the panel was not at its operating load when white was held ("
                      + ("the thermal phase was skipped" if thermal_regime is None
                         else f"thermal regime '{thermal_regime}'") + ")")
        return out
    out["nits"] = round(tail, 4)
    if not out["settled"]:
        out["why"] = (f"white was still moving at the end of the {out['hold_s']:g} s hold "
                      f"({change:+.2f} % over its last third): the level it holds is "
                      + ("at most" if change < 0 else "at least") + f" {tail:.1f} nits")
    return out


# ---------------------------------------------------------------------------
# The characterizer
# ---------------------------------------------------------------------------

class _Characterizer:
    def __init__(self, *, measure: MeasureFn, transfer: Transfer, config: CharacterizeConfig,
                 ndjson: _NdjsonWriter, events: Optional[EventWriter], clock: Clock,
                 injected_clock: bool, cold_channel: Optional[Channel]) -> None:
        self.measure = measure
        self.transfer = transfer
        self.cfg = config
        self.ndjson = ndjson
        self.events = events
        self.clock = clock
        self.injected_clock = injected_clock   # a test clock controls time → never real-sleep
        self.cold_channel = cold_channel
        self.white_xyz: Optional[tuple[float, float, float]] = None
        self.balance_noise: Optional[float] = None   # channel-balance read noise at white (held stimulus)
        self.held_white: list[tuple[float, float]] = []   # (s since white appeared, nits): the noise
        #   phase's hold of full white, straight after the thermal phase (sustained_peak_from_hold)
        self.flags: list[str] = []
        self._seq = 0

    # -- low-level present+read with an audit record ----------------------
    def _patch(self, signal: float, *, label: str, role: str) -> MeasurePatch:
        max_cv = self.transfer.max_cv
        cv = max(0, min(max_cv, round(signal * max_cv)))
        rgb = (cv, cv, cv)
        sig = to_signal([rgb], self.transfer)[0]
        return MeasurePatch(label=label, rgb=rgb, signal=sig, role=role, bit_depth=self.transfer.bit_depth)

    def _primary_patch(self, channel: Channel, *, label: str) -> MeasurePatch:
        max_cv = self.transfer.max_cv
        rgb = [0, 0, 0]
        rgb[{"R": 0, "G": 1, "B": 2}[channel]] = max_cv
        rgb_t = (rgb[0], rgb[1], rgb[2])
        sig = to_signal([rgb_t], self.transfer)[0]
        return MeasurePatch(label=label, rgb=rgb_t, signal=sig, role="characterize", bit_depth=self.transfer.bit_depth)

    def _read(self, patch: MeasurePatch, *, phase: str, read_index: int,
              note: Optional[str] = None) -> tuple[Reading, float]:
        """Present + read one patch, timing the wall-clock cost, and stream one ndjson
        record (same schema family as the measure loop, so the live readout can tail it)."""
        t0 = self.clock()
        reading = self.measure(patch)
        dt = self.clock() - t0
        seq = self._seq
        self._seq += 1
        if reading.xyz is not None and (self.white_xyz is None or reading.xyz[1] > self.white_xyz[1]):
            self.white_xyz = reading.xyz
        self.ndjson.emit({
            "t": _now(), "seq": seq, "phase": phase, "role": patch.role, "label": patch.label,
            "rgb": list(patch.rgb), "signal": [round(s, 6) for s in patch.signal],
            "read_index": read_index,
            "xyz": list(reading.xyz) if reading.xyz is not None else None,
            "yxy": list(reading.yxy) if reading.yxy is not None else None,
            "nits": reading.nits, "ok": reading.ok and reading.xyz is not None,
            "accepted": False, "read_seconds": round(dt, 4), "note": note,
        })
        return reading, dt

    def _emit_event(self, level: str, event: str, **data: Any) -> None:
        if self.events is not None:
            self.events.write(level, "characterize", event, **data)

    def _thermal_block_emit(self, rec: dict[str, Any]) -> None:
        """Per-block thermal record → the characterize ndjson (full) AND a compact STREAM-tier
        event on the spine, so mission-control sees the warm-in trajectory live during the long
        soak (the dashboard tails everything; the LLM digest drops stream tier and keeps only the
        milestone ``thermal_state`` / ``thermal_regime`` events)."""
        self.ndjson.emit(rec)
        if self.events is not None:
            self.events.write("INFO", "characterize", "thermal_block", tier="stream",
                              **{k: rec.get(k) for k in
                                 ("block", "k", "net", "gross", "state", "ref_nits",
                                  "active_channel", "op_streak", "protection_limited")})

    # -- drift: warm-up (reuse the measure loop's own warm_up) ------------
    def warm_up(self) -> dict[str, Any]:
        """Reuse :meth:`dlc.measure_loop._Loop.warm_up` so characterization measures the
        SAME warm-up mechanism calibration uses — harvesting reads-to-settle, the
        *discovered* cold channel, and the warm reference. A panel that won't settle
        within the (generous) observation bound is FLAGGED, not capped."""
        cfg = self.cfg
        # STRUCTURAL guard for the ordering invariant below (previously comment-only): the
        # reused loop numbers ITS ndjson reads from 0, so running warm_up with reads already
        # emitted would collide seq numbers in the shared stream. Fail loudly instead.
        if self._seq != 0:
            raise RuntimeError(
                "characterize warm_up must run exactly once, as the FIRST phase "
                f"(ndjson seq counter is already at {self._seq})")
        warm_cfg = MeasureLoopConfig(
            cold_channel=self.cold_channel,
            settle_threshold=cfg.warmup_settle_threshold,
            settle_required=cfg.settle_required,
            max_warmup_reads=cfg.warmup_observe_reads,
        )
        loop = _Loop(patches=[], transfer=self.transfer, measure=self.measure,
                     config=warm_cfg, ndjson=self.ndjson, events=self.events)
        settled, reads = loop.warm_up(phase="char:warmup")
        # Carry forward what warm-up discovered.
        self.cold_channel = loop.cold_channel or self.cold_channel
        if loop.white_xyz is not None and (self.white_xyz is None or loop.white_xyz[1] > self.white_xyz[1]):
            self.white_xyz = loop.white_xyz
        # Keep the shared ndjson seq monotonic. The reused loop numbered its warm-up reads
        # 0..loop.seq_counter-1; advance our counter past them so our own reads continue
        # without collision. INVARIANT: warm_up runs exactly once, as the FIRST phase (so our
        # counter is still 0 here) — enforced structurally by the guard at the top.
        self._seq = loop.seq_counter
        if not settled:
            self.flags.append(f"panel did not settle within {cfg.warmup_observe_reads} warm-up reads "
                              f"(cold channel {loop.cold_channel}) — abnormally slow warm-up or an unstable panel")
        return {"settled": settled, "reads": reads, "cold_channel": loop.cold_channel,
                "reference_xyz": list(loop.reference_xyz) if loop.reference_xyz else None}

    # -- drift: thermal regime via the CLOSED-LOOP controller (dlc.thermal) ----
    def thermal_characterize(self) -> dict[str, Any]:
        """Drive the :class:`~dlc.thermal.ThermalController`: diverse golden-ratio content scaled
        to a higher luminance to inject heat (``soak`` while the warm-in is still measured),
        gliding back to operating load and classifying the regime from the net-vs-gross of the
        warm-in drift — instead of holding a static white field (which can't reproduce the
        content-driven HDR dynamics, only warms the white point, and risks blasting peak):

        * **convergent** — warm-in settles in-band with little residual motion (SDR).
        * **fluctuating** — net stays in-band but gross is large: wanders, no steady state — HDR;
          calibrate by maintaining a consistent thermal load + frequent drift checks.
        * **warming** — net stays directional at the bound: still ramping; warm longer.

        Self-activating (a warm panel needs no soak), direction-aware (no sawtooth / over-heat),
        and the convergence threshold self-calibrates from the reference read scatter (no
        ``balance_noise`` exists yet — the noise phase runs after this). ``warmup_max_minutes <= 0``
        skips the phase entirely. Flag-don't-cap: a non-convergent panel is FLAGGED with its
        regime, never silently truncated."""
        cfg = self.cfg
        if cfg.warmup_max_minutes <= 0:
            return {"regime": None, "skipped": True, "minutes": 0.0, "reads": 0,
                    "final_creep_de_per_min": None, "net_over_gross": None,
                    "fluctuation_envelope": None, "warmin_magnitude": None, "active_channel": None,
                    "warm_balance": None, "protection_limited": False, "reason": None}
        from .thermal import ThermalController, ThermalConfig
        max_cv = self.transfer.max_cv
        # Diverse but BRIGHT-BIASED content: a mid-to-bright grey ramp + R/G/B (channel exercise),
        # golden-ratio-ordered by the controller so the running average load is held steady. Dim
        # patches are deliberately excluded — they inject almost no heat AND (in HDR) read very
        # slowly (long dark integration), so they'd waste the preheat; the fixed neutral reference
        # sensor handles the measurement, not the load content.
        greys = [round(s * max_cv) for s in (0.4, 0.55, 0.7, 0.85, 1.0)]
        content = [(g, g, g) for g in greys]
        hi = round(0.8 * max_cv)
        content += [(hi, 0, 0), (0, hi, 0), (0, 0, hi)]
        ref_nits = self.transfer.cv_to_nits(round(0.5 * max_cv))
        tcfg = ThermalConfig(
            load_reads_per_block=cfg.thermal_load_reads_per_block,
            ref_reads=cfg.thermal_ref_reads,
            window_blocks=cfg.thermal_window_blocks,
            max_blocks=cfg.thermal_max_blocks,
            k_start=cfg.thermal_k_start,
            drift_floor=cfg.warmup_settle_threshold,
            allow_soak=cfg.thermal_allow_soak,
        )
        ctrl = ThermalController(
            measure=self.measure, transfer=self.transfer, content=content, ref_nits=ref_nits,
            balance_noise=self.balance_noise,   # None here ⇒ the controller self-calibrates
            config=tcfg, clock=self.clock,
            # characterize is PRODUCING the warm baseline, so no prior one is supplied.
            emit=self._thermal_block_emit, event=self._emit_event,
        )
        res = ctrl.run()
        self.flags.extend(res.flags)
        if res.active_channel and not self.cold_channel:
            self.cold_channel = res.active_channel   # the biggest thermal mover = the cold channel
        warm_balance = ([res.warm_balance[c] for c in CHANNELS] if res.warm_balance else None)
        return {"regime": res.regime, "skipped": False,
                "minutes": res.warmup_minutes or 0.0, "reads": res.content_reads,
                "tau_patches": res.tau_patches,
                "final_creep_de_per_min": None,
                "net_over_gross": res.digest.get("net_over_gross"),
                "fluctuation_envelope": res.fluctuation_envelope,
                "warmin_magnitude": res.warmin_magnitude,
                "warm_balance": warm_balance,
                "active_channel": res.active_channel,
                "drift_threshold": res.drift_threshold,
                "protection_limited": res.protection_limited,
                "reason": res.reason,
                "converged": res.converged}

    # -- instrument: noise vs luminance ----------------------------------
    def noise_model(self) -> tuple[list[NoiseBand], dict[str, Any]]:
        cfg = self.cfg
        bands: list[NoiseBand] = []
        read_times_bright: list[float] = []
        levels = sorted(set(cfg.noise_levels), reverse=True)   # brightest first → white anchor
        for li, level in enumerate(levels):
            patch = self._patch(level, label=f"noise_{level:.3f}", role="characterize")
            full_white = li == 0 and level >= 1.0 - 1e-9
            shown_at = self.clock()
            # Discard the post-transition settle read(s), then hold the stimulus and read.
            for d in range(max(0, cfg.settle_discard)):
                self._read(patch, phase="char:noise", read_index=-(d + 1), note="settle-discard")
            reads: list[tuple[float, float, float]] = []
            for ri in range(cfg.noise_reads):
                reading, dt = self._read(patch, phase="char:noise", read_index=ri)
                if reading.xyz is not None:
                    reads.append(reading.xyz)
                    if li == 0:
                        read_times_bright.append(dt)
                    if full_white:
                        self.held_white.append((self.clock() - shown_at, reading.xyz[1]))
            if not reads:
                self.flags.append(f"no usable read at signal {level:.3f} during noise characterization")
                continue
            mean = _mean_xyz(reads)
            anchor = self.white_xyz or mean
            sigma_de = _sigma_de(reads, anchor)
            ys = [r[1] for r in reads]
            sigma_rel = (_pstd(ys) / _mean(ys)) if _mean(ys) > 0 else None
            band = NoiseBand(nits=round(mean[1], 6), sigma_de=round(sigma_de, 6),
                             sigma_rel=(round(sigma_rel, 6) if sigma_rel is not None else None),
                             reads=len(reads))
            bands.append(band)
            if li == 0 and len(reads) >= 2:
                # The channel-balance read noise on a HELD white stimulus — the purest floor
                # for the drift threshold (read noise only, no creep), so the interleaved drift
                # reference trips on real temperature movement, not on meter jitter.
                bals = [normalized_channels(r) for r in reads]
                self.balance_noise = round(max(_pstd([b[c] for b in bals]) for c in CHANNELS), 6)
            self._emit_event("INFO", "noise_band", nits=band.nits, sigma_de=band.sigma_de, reads=band.reads)
        bands.sort(key=lambda b: b.nits)
        # White repeatability is the canary for meter/correction trouble.
        if bands and bands[-1].sigma_de > cfg.abnormal_white_sigma_de:
            self.flags.append(f"read-to-read σ at white is {bands[-1].sigma_de:.3f} ΔE "
                              f"(> {cfg.abnormal_white_sigma_de:.3f}) — check the meter seating / correction")
        read_overhead = round(sorted(read_times_bright)[len(read_times_bright) // 2], 4) if read_times_bright else None
        return bands, {"bands": [b.as_dict() for b in bands], "read_overhead_s": read_overhead}

    # -- display: native white/black/primaries ---------------------------
    def native_levels(self) -> dict[str, Any]:
        cfg = self.cfg
        # Native black.
        black_patch = self._patch(0.0, label="native_black", role="characterize")
        black_reads = [r for r in (self._read(black_patch, phase="char:native", read_index=i)[0].xyz
                                   for i in range(cfg.black_reads)) if r is not None]
        black_nits = round(_mean_xyz(black_reads)[1], 6) if black_reads else None
        if not black_reads:
            self.flags.append("no usable native-black read")
        # Native white (re-read the full-white stimulus; the noise pass already anchored it).
        white_patch = self._patch(1.0, label="native_white", role="characterize")
        white_reads = [r for r in (self._read(white_patch, phase="char:native", read_index=i)[0].xyz
                                   for i in range(cfg.primary_reads)) if r is not None]
        white_mean = _mean_xyz(white_reads) if white_reads else self.white_xyz
        white_xy = list(_xy(white_mean)) if white_mean else None
        white_nits = round(white_mean[1], 6) if white_mean else None
        # Native primaries (full R/G/B).
        primaries: dict[str, list[float]] = {}
        for ch in CHANNELS:
            patch = self._primary_patch(ch, label=f"native_{ch}")
            reads = [r for r in (self._read(patch, phase="char:native", read_index=i)[0].xyz
                                 for i in range(cfg.primary_reads)) if r is not None]
            if reads:
                primaries[ch] = [round(c, 6) for c in _xy(_mean_xyz(reads))]
        return {"white_xy": white_xy, "white_nits": white_nits, "black_nits": black_nits,
                "primaries": primaries or None}

    # -- display: EOTF + luminance-dependent white -----------------------
    def eotf_white_sweep(self) -> dict[str, Any]:
        """Full-field grey sweep measuring the panel's actual EOTF and its luminance-dependent
        white point — the HDR-specific DIP refinement (additive; harmless for SDR).

        For each signal level we compare the MEASURED luminance to the REQUESTED luminance
        (``transfer.cv_to_nits`` — PQ-absolute for HDR), and record the white chromaticity.

        Populates two DIP fields:
          * ``eotf_undershoot`` — the median ``measured/requested - 1`` over the **reachable**
            (sub-peak) levels: a calibratable gain (e.g. -0.06 = ~6% below target). Clipped
            levels (request beyond the panel's physical peak) are EXCLUDED — that error is the
            peak ceiling, not a gain, and is already captured by ``native_white_nits``.
          * ``white_vs_luminance`` — ``[[nits, x, y], ...]`` ascending: the grey axis isn't a
            single white, so calibration must target the right white at each level, not one.

        ``eotf_reads <= 0`` (or no levels) skips the phase. Full per-level data goes to the
        ndjson (``char:eotf``) + the digest; the DIP keeps the scalar + the white map."""
        cfg = self.cfg
        if cfg.eotf_reads <= 0 or not cfg.eotf_levels:
            return {"eotf_undershoot": None, "white_vs_luminance": None, "skipped": True, "points": []}
        max_cv = self.transfer.max_cv
        samples: list[tuple[float, float, float, float]] = []   # (target_nits, measured_nits, x, y)
        for level in sorted(set(cfg.eotf_levels)):
            cv = max(0, min(max_cv, round(level * max_cv)))
            target_nits = self.transfer.cv_to_nits(cv)
            patch = self._patch(level, label=f"eotf_{level:.3f}", role="characterize")
            reads = [r for r in (self._read(patch, phase="char:eotf", read_index=i)[0].xyz
                                 for i in range(cfg.eotf_reads)) if r is not None]
            if not reads:
                continue
            mean = _mean_xyz(reads)
            measured_nits = mean[1]
            x, y = _xy(mean)
            samples.append((target_nits, measured_nits, x, y))
            self._emit_event("INFO", "eotf_point", signal=round(level, 4),
                             target_nits=round(target_nits, 3), measured_nits=round(measured_nits, 3),
                             x=round(x, 5), y=round(y, 5))
        if not samples:
            self.flags.append("EOTF sweep: no usable reads")
            return {"eotf_undershoot": None, "white_vs_luminance": None, "skipped": False, "points": []}
        white_vs_luminance = sorted(
            ([round(m, 4), round(x, 5), round(y, 5)] for (_t, m, x, y) in samples),
            key=lambda row: row[0])
        # Undershoot from the REACHABLE levels only — exclude the clip (request > physical peak),
        # whose error is the peak ceiling (native_white_nits), not a calibratable gain.
        measured_peak = max(m for (_t, m, _x, _y) in samples)
        ratios = [(m / t - 1.0) for (t, m, _x, _y) in samples
                  if t > 0 and m > 0 and t <= measured_peak * 1.02]
        undershoot = round(_median(ratios), 5) if ratios else None
        points = [{"target_nits": round(t, 3), "measured_nits": round(m, 3),
                   "x": round(x, 5), "y": round(y, 5)} for (t, m, x, y) in samples]
        self._emit_event("INFO", "eotf_sweep", undershoot=undershoot, points=len(samples),
                         clipped=len(samples) - len(ratios))
        return {"eotf_undershoot": undershoot, "white_vs_luminance": white_vs_luminance,
                "skipped": False, "points": points}

    # -- display: step-response settle (dwell-based) ---------------------
    def settle(self) -> dict[str, Any]:
        """Measure the post-transition dwell at which a reading already matches the panel's final
        settled value — the usable "wait this long after showing a patch before reading."

        Force a step (from a contrasting level), then read cumulatively, tagging each read with its
        **post-transition START time** (``t_start``). Read until consecutive reads agree (the panel
        reached steady state), then the settle is the EARLIEST ``t_start`` whose read already
        matches that final value. This can't be inflated by slow dark-patch integrations: a panel
        that settled within the first integration reports ~0 even when each read takes 7 s (the old
        method reported ~28 s = 3-4 dark reads). The blind spot is below one integration — which is
        exactly the region the meter's own integration has already averaged out. A reading that
        never stabilises (ongoing droop / instability) is FLAGGED, not capped."""
        cfg = self.cfg
        out: dict[str, float] = {}
        observed: dict[str, dict[str, Any]] = {}
        first_read: dict[str, dict[str, float]] = {}
        for name, level in cfg.settle_levels.items():
            from_level = 0.0 if level >= 0.5 else 1.0
            from_reading, _ = self._read(
                self._patch(from_level, label=f"settle_{name}_from", role="characterize"),
                phase="char:settle", read_index=-1, note="transition-from")
            patch = self._patch(level, label=f"settle_{name}", role="characterize")
            t_trans = self.clock()                       # the step happens at the first target read's show
            samples: list[tuple[float, tuple[float, float, float]]] = []   # (t_start, xyz)
            consecutive = 0
            reached = False
            for ri in range(cfg.settle_observe_reads):
                t_start = self.clock() - t_trans         # post-transition start time of THIS read
                reading, _dt = self._read(patch, phase="char:settle", read_index=ri)
                if reading.xyz is None:
                    consecutive = 0
                    continue
                samples.append((t_start, reading.xyz))
                if len(samples) >= 2:
                    anchor = self.white_xyz or reading.xyz
                    de = delta_e2000(xyz_to_lab(samples[-1][1], anchor), xyz_to_lab(samples[-2][1], anchor))
                    consecutive = consecutive + 1 if de <= cfg.settle_threshold_de else 0
                    if consecutive >= cfg.settle_required:
                        reached = True
                        break
            if not samples:
                observed[name] = {"settled": False, "reads": 0}
                self.flags.append(f"{name} settle: no usable read")
                continue
            # Final settled value = mean of the agreeing tail; settle = earliest read that matches it.
            stable_xyz = _mean_xyz([s[1] for s in samples[-(cfg.settle_required + 1):]])
            anchor = self.white_xyz or stable_xyz
            stable_lab = xyz_to_lab(stable_xyz, anchor)
            settle_t: Optional[float] = None
            for t_start, xyz in samples:
                if delta_e2000(xyz_to_lab(xyz, anchor), stable_lab) <= cfg.settle_threshold_de:
                    settle_t = max(0.0, round(t_start, 4))
                    break
            if reached and settle_t is not None:
                out[name] = settle_t
                observed[name] = {"settled": True, "settle_seconds": settle_t, "reads": len(samples)}
                # The same step in LIGHT: the first read after it against the settled tail. The ΔE
                # test above is anchored to white, so near black it passes a read that is tens of
                # percent off; this ratio is what tells a clean first dark read from one that still
                # carries the bright patch before it.
                later = [s[1][1] for s in samples[1:]][-cfg.settle_required:]   # never the first read itself
                tail_y = sum(later) / len(later) if later else 0.0
                if tail_y > 0 and len(later) >= 2 and from_reading.xyz is not None:
                    first_read[name] = {"rel_y": round(samples[0][1][1] / tail_y - 1.0, 6),
                                        "from_nits": round(float(from_reading.xyz[1]), 6),
                                        "to_nits": round(float(tail_y), 6)}
                    observed[name]["first_read_rel_y"] = first_read[name]["rel_y"]
            else:
                observed[name] = {"settled": False, "reads": len(samples)}
                self.flags.append(f"{name} settle did not stabilize within {cfg.settle_observe_reads} reads "
                                  "— ongoing droop/instability (FLAG, not capped)")
            self._emit_event("INFO" if reached else "WARN", "settle", patch_level=name,
                             settled=reached, settle_seconds=observed[name].get("settle_seconds"),
                             reads=len(samples))
        # The conservative worst case is what calibration should wait out.
        settle_seconds = max(out.values()) if out else None
        return {"settle_seconds": settle_seconds, "settle_by_level": (out or None), "observed": observed,
                "settle_first_read": (first_read or None)}

    # -- drift: post-warm creep ------------------------------------------
    def creep(self) -> dict[str, Any]:
        """Post-warm creep: hold ONE neutral stimulus and watch it drift over the window.
        Anchored on the FIRST in-window read (same stimulus throughout) so the ΔE reflects
        only temperature creep — NOT the warm-up reference's cold-channel bias, which would
        otherwise contaminate it (a held warm panel must read 0 creep, not the bias offset)."""
        cfg = self.cfg
        patch = self._patch(0.5, label="creep_ref", role="neutral_ref")
        ref: Optional[tuple[float, float, float]] = None   # first usable read = the in-window anchor
        ref_lab = None
        ref_bal = None
        anchor = self.white_xyz
        t0 = 0.0
        des: list[tuple[float, float]] = []     # (elapsed_min, ΔE vs the first creep read)
        bal_deltas: list[float] = []            # channel-balance deltas vs the first creep read
        for ri in range(cfg.creep_reads):
            if cfg.creep_dwell_s and ri and not self.injected_clock:
                # Real runs spread the creep window over wall time; an injected (test) clock
                # controls time itself, so never sleep there (keeps the clock seam honest).
                time.sleep(cfg.creep_dwell_s)
            reading, _dt = self._read(patch, phase="char:creep", read_index=ri)
            if reading.xyz is None:
                continue
            if ref is None:
                ref = reading.xyz
                t0 = self.clock()
                anchor = self.white_xyz or ref
                ref_lab = xyz_to_lab(ref, anchor)
                ref_bal = normalized_channels(ref)
                continue
            elapsed_min = max(0.0, (self.clock() - t0) / 60.0)
            des.append((elapsed_min, delta_e2000(xyz_to_lab(reading.xyz, anchor), ref_lab)))
            cur_bal = normalized_channels(reading.xyz)
            bal_deltas.append(max(abs(cur_bal[c] - ref_bal[c]) for c in CHANNELS))
        # Creep rate: ΔE accrued over the window, per minute (None if the window had no
        # time span — e.g. a synthetic clock that didn't advance, or too few usable reads).
        creep_rate: Optional[float] = None
        if des:
            last_min, last_de = des[-1]
            creep_rate = round(last_de / last_min, 5) if last_min > 1e-6 else None
        return {"creep_rate_de_per_min": creep_rate, "samples": len(des),
                "max_balance_delta": (round(max(bal_deltas), 6) if bal_deltas else None),
                "max_de": (round(max(d for _, d in des), 4) if des else None)}

    # -- recommendations derived from the measured axes ------------------
    def recommend(self, *, bands: Sequence[NoiseBand], read_overhead_s: Optional[float],
                  settle_seconds: Optional[float], creep: dict[str, Any],
                  thermal_regime: Optional[str] = None) -> dict[str, Any]:
        cfg = self.cfg
        # Drift threshold (channel-balance space, matching evaluate_drift): set above the
        # measured read-to-read *channel-balance* noise on a held white (creep excluded) so
        # real temperature creep trips it but meter jitter does not. Derived ONLY from a
        # balance-space estimate — we deliberately do NOT fall back to relative-luminance σ,
        # which lives in a different space (luminance dispersion, largely common-mode) and
        # would conflate units. None when no balance estimate exists → the loop keeps its
        # conservative default rather than a guess.
        drift_threshold = (round(max(0.003, 3.0 * self.balance_noise), 6)
                           if self.balance_noise and self.balance_noise > 0 else None)
        # Neutral interval: how many patches before accumulated creep would exceed the
        # calibration read tolerance, given the per-patch time (measured read time + the
        # measured settle dwell each patch pays). Framed entirely in ΔE so the units are
        # consistent. Coarse priors the LLM can override.
        creep_rate = creep.get("creep_rate_de_per_min")
        neutral_interval: Optional[int] = None
        if creep_rate is not None:
            per_patch_min = ((read_overhead_s or 2.0) + (settle_seconds or 0.0)) / 60.0
            creep_per_patch = creep_rate * per_patch_min
            if creep_per_patch <= 1e-9:
                neutral_interval = 32
            else:
                neutral_interval = int(max(4, min(32, math.floor(cfg.read_tolerance_de / creep_per_patch))))
        if thermal_regime == "fluctuating":
            # No steady state (HDR): the steady-creep estimate is meaningless — re-reference the
            # drift frequently no matter what, since the temperature moves second by second.
            neutral_interval = 4 if neutral_interval is None else min(4, neutral_interval)
        return {"recommended_drift_threshold": drift_threshold,
                "recommended_neutral_interval": neutral_interval}


def run_characterization(
    *,
    measure: MeasureFn,
    transfer: Transfer,
    config: Optional[CharacterizeConfig] = None,
    cold_channel: Optional[Channel] = None,
    display: str = "characterized",
    events: Optional[EventWriter] = None,
    ndjson_path: Optional[Path] = None,
    clock: Optional[Clock] = None,
) -> CharacterizeResult:
    """Run a full characterization pass over the single :data:`MeasureFn` seam and return
    the measured :class:`CharacterizeResult` (whose ``dip`` the caller stamps with the
    display name / build date / instrument / correction). Writes ``characterize.ndjson``
    when ``ndjson_path`` is given. ``clock`` defaults to :func:`time.monotonic`; tests
    inject a deterministic stand-in so settle / creep timing is reproducible."""
    cfg = config or CharacterizeConfig()
    ndjson = _NdjsonWriter(ndjson_path)
    ch = _Characterizer(measure=measure, transfer=transfer, config=cfg, ndjson=ndjson,
                        events=events, clock=clock or time.monotonic,
                        injected_clock=clock is not None, cold_channel=cold_channel)

    warm = ch.warm_up()
    thermal = ch.thermal_characterize()      # learn (or classify) the panel's thermal regime first
    bands, noise = ch.noise_model()          # ... then measure noise/settle/native on the warm panel
    native = ch.native_levels()
    eotf = ch.eotf_white_sweep()             # measured EOTF + luminance-dependent white (HDR refinement)
    settle = ch.settle()
    creep = ch.creep()
    rec = ch.recommend(bands=bands, read_overhead_s=noise.get("read_overhead_s"),
                       settle_seconds=settle.get("settle_seconds"), creep=creep,
                       thermal_regime=thermal.get("regime"))

    noise_floor = _noise_floor_nits(bands, cfg.read_tolerance_de, native.get("black_nits"))
    # The sustained peak: where the noise phase's held warm white ended (no extra stimulus).
    sustained = sustained_peak_from_hold(
        ch.held_white, thermal_regime=(None if thermal.get("skipped") else thermal.get("regime")))
    notes = list(ch.flags)
    if sustained["nits"] is not None and sustained["why"]:
        notes.append("sustained peak: " + sustained["why"])

    dip = DisplayInstrumentProfile(
        display=display,
        noise_model=bands,
        noise_floor_nits=(round(noise_floor, 6) if noise_floor is not None else None),
        read_overhead_s=noise.get("read_overhead_s"),
        settle_seconds=settle.get("settle_seconds"),
        settle_by_level=settle.get("settle_by_level"),
        settle_first_read=settle.get("settle_first_read"),
        native_white_xy=native.get("white_xy"),
        native_white_nits=native.get("white_nits"),
        sustained_peak_nits=sustained["nits"],
        sustained_peak_evidence=sustained,
        native_black_nits=native.get("black_nits"),
        native_primaries=native.get("primaries"),
        eotf_undershoot=eotf.get("eotf_undershoot"),
        white_vs_luminance=eotf.get("white_vs_luminance"),
        warmup_reads_to_settle=(warm.get("reads") if warm.get("settled") else None),
        thermal_tau_patches=thermal.get("tau_patches"),
        warmup_minutes=(thermal.get("minutes") if thermal.get("regime") == "convergent" else None),
        fluctuation_envelope=thermal.get("fluctuation_envelope"),
        warmin_magnitude=thermal.get("warmin_magnitude"),
        warm_balance=thermal.get("warm_balance"),
        thermal_regime=thermal.get("regime"),
        cold_channel=ch.cold_channel,
        creep_rate_de_per_min=creep.get("creep_rate_de_per_min"),
        recommended_neutral_interval=rec.get("recommended_neutral_interval"),
        recommended_drift_threshold=(rec.get("recommended_drift_threshold")
                                     or thermal.get("drift_threshold")),
        notes=notes,
    )

    needs = bool(ch.flags)
    question = None
    if needs:
        question = ("characterization surfaced abnormal panel/meter behaviour: "
                    + "; ".join(ch.flags)
                    + " — accept the learned profile (the calibration loop will use it as priors and "
                    "still flag per-patch), or recharacterize?")

    digest = {
        "warm": warm.get("settled"),
        "warmup_reads_to_settle": dip.warmup_reads_to_settle,
        "thermal_regime": thermal.get("regime"),
        "warmup_minutes": dip.warmup_minutes,
        "thermal_final_creep_de_per_min": thermal.get("final_creep_de_per_min"),
        "thermal_net_over_gross": thermal.get("net_over_gross"),
        "fluctuation_envelope": dip.fluctuation_envelope,
        "warmin_magnitude": dip.warmin_magnitude,
        "cold_channel": ch.cold_channel,
        "noise": noise["bands"],
        "noise_floor_nits": dip.noise_floor_nits,
        "read_overhead_s": dip.read_overhead_s,
        "native_white_xy": dip.native_white_xy,
        "native_white_nits": dip.native_white_nits,
        "sustained_peak_nits": dip.sustained_peak_nits,
        "sustained_peak": sustained,
        "native_black_nits": dip.native_black_nits,
        "native_primaries": dip.native_primaries,
        "eotf_undershoot": dip.eotf_undershoot,
        "white_vs_luminance": dip.white_vs_luminance,
        "eotf_points": eotf.get("points"),
        "settle_seconds": dip.settle_seconds,
        "settle_by_level": dip.settle_by_level,
        "settle_first_read": dip.settle_first_read,
        "creep_rate_de_per_min": dip.creep_rate_de_per_min,
        "recommended_neutral_interval": dip.recommended_neutral_interval,
        "recommended_drift_threshold": dip.recommended_drift_threshold,
        "flags": list(ch.flags),
        "needs_adjudication": needs,
    }
    if events is not None:
        events.write("INFO" if not needs else "WARN", "characterize", "completed",
                     bands=len(bands), warm=warm.get("settled"), flags=len(ch.flags))

    return CharacterizeResult(dip=dip, digest=digest, flags=list(ch.flags),
                              needs_adjudication=needs, question=question,
                              ndjson_path=str(ndjson_path) if ndjson_path else None)
