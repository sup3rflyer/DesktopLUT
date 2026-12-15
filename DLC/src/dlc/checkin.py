"""§12 timed check-in assembly — the NON-BLOCKING evidence packet for the overseeing LLM.

Moved verbatim out of ``calibrate.py`` in the fable Phase 8 audit (Phase 7b RFC item R2:
a narrow-coupling block extracted BEFORE the evidence-packet redesign, so the redesign
lands here instead of churning the orchestrator twice). The functions take the live
:class:`~dlc.calibrate.Calibration` orchestrator (``cal``) — the check-in *state* (window
clock, tally snapshot, events byte offset, latest-metric snapshots) deliberately stays on
the orchestrator, where the stages that feed it live; this module owns the *assembly*.

DESIGN LAW (do not regress): a check-in NEVER pauses the spine and carries NO
recommendation/accept for anyone to rubber-stamp. It is the spine collecting the evidence
since the last check-in — warnings, the max ΔE actually read, re-read / repeated patches,
non-stopper anomalies — and handing it to the LLM EVERY TIME so the LLM applies judgment
("ΔE high but that's the panel limit"; "patch re-read twice but the latest read is normal
→ self-corrected") and intervenes ONLY if it sees a real problem. Run-stoppers are a
SEPARATE mechanism (adjudicated seams — :mod:`dlc.adjudication`). The LLM consumes this
from the running (background) spine out of band — emit-only, no exit-10 gate. This is the
point of DLC: LLM intelligence consuming tools+data, not a deterministic program.

Spine-tier: stdlib only, imports nothing from the rest of DLC.
"""

from __future__ import annotations

import json
import math
import time
from typing import Any, Optional

# Severity rank for the evidence packet's warning list (lower = more severe = kept first
# when the inline cap truncates): a stall is a run-threatening event, an anomaly is a
# threshold ping, a read-plausibility anomaly is the most routine of the three.
_WARNING_SEVERITY = {"stall": 0, "anomaly": 1, "read_plausibility_anomaly": 2}

# The NO-DARK-WINDOW ceiling (owner rule, 2026-07-05 / fable Phase 8): on an
# LLM-ADJUDICATED run (anything but the sim/CI AutoAdjudicator) there must never be a
# window longer than this without a check-in while the spine is executing — a 5-hour
# measure phase that is only looked at at its start and end is exactly what §12 exists
# to prevent. Enforced at the Calibration ctor: a disabled (0) or longer interval is
# clamped to this ceiling on adjudicated runs (--auto keeps the free choice — a
# rubber-stamped sim run has no LLM watching). The cadence is delivered by wall-clock
# backstops on EVERY long path: the measure loop's read funnel + soak blocks
# (measure_loop._Loop), the optimizer's per-probe-read hook, and characterize's
# instrumented reads (calibrate.py).
NO_DARK_WINDOW_CEILING_S = 1200.0

# Milestone de-dupe (2026-09-24 owner report: "48 % + 50 % and other close check-ins seem
# unnecessary"). A progress milestone (25/50/75 %) adds nothing when ANY packet already went
# out within half a milestone step of progress — the timer packet at 48 % already said
# everything the 50 % one would. Progress units, not seconds, so it scales with stage length
# and never suppresses a milestone on a short stage whose milestones are far apart in progress.
# Likewise in time, across emitters: a milestone is redundant when any packet went out less than
# a quarter of the check-in interval ago (75 s at the 300 s default) — the orchestrator's packet
# just before a verify loop's 25 %, or a short refine round's milestones 48 s apart. Scaled to the
# operator's chosen cadence, not a fixed number of seconds; the timer still bounds every gap.
MILESTONE_STEP = 0.25
MILESTONE_DEDUPE_FRAC = MILESTONE_STEP / 2
MILESTONE_DEDUPE_INTERVAL_FRAC = MILESTONE_STEP

__all__ = [
    "CheckinWindow",
    "MILESTONE_DEDUPE_FRAC",
    "MILESTONE_DEDUPE_INTERVAL_FRAC",
    "MILESTONE_STEP",
    "emit_checkin",
    "maybe_timed_checkin",
    "window_evidence",
    "checkin_digest",
    "checkin_evidence",
    "run_overview",
    "events_since_last_checkin",
    "latest_checkin_metrics",
    "events_size",
]


class CheckinWindow:
    """The ONE §12 evidence window every check-in emitter in a run shares.

    Two emitters feed the LLM: the orchestrator (stage boundaries, optimizer iterations, probe
    reads, refine rounds) and the measure loop (progress milestones + its wall-clock backstop).
    They used to keep separate clocks, so each fired on its own schedule and the owner saw pairs
    seconds apart — a loop packet at 98 % and the orchestrator's stage-end packet right after it
    (whose clock still dated from the previous stage), or a timer packet at 48 % and the 50 %
    milestone 16 s later. With one shared window, ANY packet resets the cadence for ALL emitters,
    and each packet's evidence covers exactly the events since the previous packet of either kind.
    """

    __slots__ = ("monotonic", "tally", "pos")

    def __init__(self) -> None:
        self.monotonic: Optional[float] = None   # when the last packet (any emitter) went out
        self.tally: dict[str, int] = {}          # RunLog tally at that moment (the since-last delta)
        # events.jsonl byte offset at that moment; None = nobody has said where evidence starts
        # yet (the file is append-only across a resumed run's processes — never assume byte 0)
        self.pos: Optional[int] = None

    def age(self, now: Optional[float] = None) -> Optional[float]:
        """Seconds since the last packet, or None before the window is anchored."""
        if self.monotonic is None:
            return None
        return (time.monotonic() if now is None else now) - self.monotonic

    def advance(self, runlog: Any, now: Optional[float] = None) -> None:
        """Close the current window: the next packet's evidence starts here."""
        self.monotonic = time.monotonic() if now is None else now
        self.tally = dict(runlog.tally) if runlog is not None else {}
        self.pos = _file_size(runlog.path) if runlog is not None else 0


def _file_size(path: Any) -> int:
    try:
        return path.stat().st_size
    except (OSError, AttributeError):
        return 0


def maybe_timed_checkin(cal: Any, trigger: str) -> None:
    """Emit a rich evidence packet for the overseeing LLM once the wall-clock floor has
    elapsed since the last packet from ANY emitter (§12, the shared :class:`CheckinWindow`).
    Disabled at interval 0; the first checkpoint only anchors the clock. See the module
    docstring's DESIGN LAW — emit-only, never a gate."""
    if cal._checkin_interval_s <= 0 or cal.runlog is None:
        return
    now = time.monotonic()
    if cal._last_checkin_monotonic is None:
        # First checkpoint just anchors the clock — no immediate ping at second 0.
        cal._checkin_window.advance(cal.runlog, now)
        return
    if now - cal._last_checkin_monotonic < cal._checkin_interval_s:
        return
    _emit(cal, trigger, "timer", now)


def emit_checkin(cal: Any, trigger: str, kind: str) -> None:
    """Emit a packet NOW, regardless of the timer — for an event that is itself new evidence
    the LLM should judge as it happens (a refine round's scored result and the loop's
    continue/stop reasoning), not a heartbeat. Still resets the shared window, so the timer
    doesn't re-fire right behind it. Emit-only, never a gate; no-op without a run log or when
    check-ins are disabled (sim/CI)."""
    if cal._checkin_interval_s <= 0 or cal.runlog is None:
        return
    _emit(cal, trigger, kind, time.monotonic())


def _emit(cal: Any, trigger: str, kind: str, now: float) -> None:
    age = cal._checkin_window.age(now)
    seq = int(cal.calib.get("checkin_seq", 0)) + 1
    cal.calib["checkin_seq"] = seq
    digest = checkin_digest(cal, trigger, seq=seq,
                            elapsed_since_checkin_s=round(age, 1) if age is not None else 0.0)
    digest["kind"] = kind
    # Reset the window AFTER building the digest, BEFORE emitting, so the next window starts
    # clean and the check_in event itself isn't counted into it.
    cal._checkin_window.advance(cal.runlog, now)
    cal.runlog.check_in(trigger, **digest)   # EMIT-ONLY: evidence for the LLM, never a gate


def checkin_digest(cal: Any, trigger: str, *, seq: int = 0,
                   elapsed_since_checkin_s: float = 0.0) -> dict[str, Any]:
    """The rich check-in payload: the run overview, what happened since the last check-in,
    and the latest live metrics — exactly what a supervising LLM needs to judge "continue?"."""
    return {
        "seq": seq,
        "elapsed_since_checkin_s": elapsed_since_checkin_s,
        "overview": run_overview(cal, trigger),
        "since_last": events_since_last_checkin(cal),
        "evidence": checkin_evidence(cal),
        "metrics": latest_checkin_metrics(cal),
    }


def events_size(cal: Any) -> int:
    """Current byte size of events.jsonl (the check-in evidence window high-water mark)."""
    return _file_size(cal.runlog.path) if cal.runlog else 0


def checkin_evidence(cal: Any) -> dict[str, Any]:
    """The REAL evidence since the last check-in (any emitter) — see :func:`window_evidence`."""
    if cal.runlog is None:
        return {"reads": 0, "max_dE": None, "max_dE_patch": None, "warnings": []}
    return window_evidence(cal.runlog.path, cal._last_checkin_pos or 0)


# Reads whose ΔE is NOT the calibration error at a target patch, so they never set the window's
# max ΔE (the dashboard's live ΔE excludes the same population): warm-up reads are the reference
# patch still settling, and a build probe reads an optimizer DRIVE — the panel's response at a
# code the optimizer chose, not a colour the calibration is meant to hit. Probes get their own
# summary instead.
_NON_TARGET_ROLES = frozenset({"warmup", "probe"})


def _is_probe_read(data: dict[str, Any]) -> bool:
    return data.get("role") == "probe" or data.get("disposition") == "probe"


def _worst_read(e: dict[str, Any], data: dict[str, Any]) -> dict[str, Any]:
    """Which read set the max ΔE — enough to find it and judge it without the firehose."""
    return {k: v for k, v in (("label", data.get("label")), ("role", data.get("role")),
                              ("phase", e.get("phase")), ("stage", e.get("stage")),
                              ("rgb", data.get("rgb")), ("signal", data.get("signal")),
                              ("Y", data.get("Y")), ("xy", data.get("xy")),
                              ("read_index", data.get("read_index")),
                              ("disposition", data.get("disposition")), ("time", e.get("time")))
            if v is not None}


def window_evidence(path: Any, pos: int, *,
                    skip_kinds: tuple[str, ...] = ()) -> dict[str, Any]:
    """The REAL evidence in an events.jsonl window, read back from byte offset ``pos``:
    every warning/anomaly (with detail), the max ΔE actually read + which patch, and the
    read count. This is data for the LLM to JUDGE — deliberately NOT a verdict and NOT a
    recommendation. The full firehose is always on disk; this is the at-a-glance packet.
    ``skip_kinds`` drops warnings (by event name or ``kind``) a caller already carries in its
    own packet (the measure loop inlines its read-plausibility flags as ``new_anomalies``).

    The ΔE is each ``patch_read``'s own ``dE`` (the run's one metric, named in ``dE_metric``;
    see :meth:`dlc.events.RunLog.patch_read`). ``max_dE`` / ``max_dE_patch`` (its label) /
    ``max_dE_read`` (where it was read: role, phase, code, signal, Y, xy) cover target-patch
    reads; ``scored_reads`` counts the reads that carried a ΔE. Build-probe reads are summarised
    apart in ``probe`` (count + max ΔE at a drive), and warm-up reads are left out of both.
    During ``characterize``, any ``thermal_block``, ``noise_band``, ``eotf_point``, ``eotf_sweep``,
    or ``settle`` events seen in the window are folded into an optional ``characterize`` summary
    (omitted outside characterize)."""
    out: dict[str, Any] = {"reads": 0, "max_dE": None, "max_dE_patch": None, "warnings": []}
    scored = 0
    metric: Optional[str] = None
    worst: Optional[dict[str, Any]] = None
    probe: dict[str, Any] = {"reads": 0, "max_dE": None, "max_dE_patch": None}
    char: dict[str, Any] = {"thermal_blocks": 0, "noise_bands": 0, "eotf_points": 0, "settle": 0}
    char_seen = False
    try:
        with path.open("r", encoding="utf-8") as fh:
            fh.seek(pos or 0)
            lines = fh.readlines()
    except (OSError, AttributeError):
        return out
    for ln in lines:
        ln = ln.strip()
        if not ln:
            continue
        try:
            e = json.loads(ln)
        except ValueError:
            continue
        ev = e.get("event")
        data = e.get("data") or {}
        if ev == "patch_read":
            out["reads"] += 1
            de = data.get("dE")
            if not isinstance(de, (int, float)) or isinstance(de, bool) or not math.isfinite(de):
                continue
            metric = data.get("dE_metric") or metric
            if _is_probe_read(data):
                probe["reads"] += 1
                if probe["max_dE"] is None or de > probe["max_dE"]:
                    probe["max_dE"] = round(de, 3)
                    probe["max_dE_patch"] = data.get("label") or data.get("signal")
                continue
            if data.get("role") in _NON_TARGET_ROLES:
                continue
            scored += 1
            if out["max_dE"] is None or de > out["max_dE"]:
                out["max_dE"] = round(de, 3)
                out["max_dE_patch"] = data.get("label") or data.get("role") or data.get("signal")
                worst = _worst_read(e, data)
        elif ev == "thermal_block":
            char_seen = True
            char["thermal_blocks"] += 1
            char["last_event"] = ev
            tb = {k: data[k] for k in ("block", "state", "k", "ref_nits", "net", "gross",
                                       "active_channel", "op_streak", "protection_limited")
                  if k in data}
            if tb:
                char["latest_thermal_block"] = tb
        elif ev == "noise_band":
            char_seen = True
            char["noise_bands"] += 1
            char["last_event"] = ev
            nb = {k: data[k] for k in ("nits", "sigma_de", "reads") if k in data}
            if nb:
                char["latest_noise_band"] = nb
        elif ev == "eotf_point":
            char_seen = True
            char["eotf_points"] += 1
            char["last_event"] = ev
        elif ev == "eotf_sweep":
            char_seen = True
            char["last_event"] = ev
            es = {k: data[k] for k in ("undershoot", "points", "clipped") if k in data}
            if es:
                char["eotf_sweep"] = es
        elif ev == "settle":
            char_seen = True
            char["settle"] += 1
            char["last_event"] = ev
            st = {k: data[k] for k in ("patch_level", "settled", "settle_seconds", "reads") if k in data}
            if st:
                char["latest_settle"] = st
        elif ev in ("anomaly", "read_plausibility_anomaly", "stall"):
            if ev in skip_kinds or data.get("kind") in skip_kinds:
                continue
            w = {"event": ev, "stage": e.get("stage")}
            for k in ("kind", "label", "reason", "message", "detail", "attempt"):
                if k in data:
                    w[k] = data[k]
            out["warnings"].append(w)
    if worst is not None:
        out["max_dE_read"] = worst
    if scored or probe["reads"]:
        out["scored_reads"] = scored
        out["dE_metric"] = metric
    if probe["reads"]:
        out["probe"] = probe
    if char_seen:
        out["characterize"] = char
    # Per-type totals BEFORE any truncation, so the cap can never hide the SCALE of a
    # problem (25 shown of 400 read-anomalies is a different judgment than 25 of 26).
    counts: dict[str, int] = {}
    for w in out["warnings"]:
        counts[w["event"]] = counts.get(w["event"], 0) + 1
    if counts:
        out["warning_counts"] = counts
    # Worst-first, then cap (fable Phase 8, from the 7a lead): a stall outranks an anomaly
    # outranks a read-plausibility ping, so truncation drops the LEAST severe events — the
    # old arrival-order cap could bury the one stall under 25 routine read anomalies. The
    # sort is stable, so chronology is preserved within each severity class (the "re-read
    # twice but the latest is normal" judgment still reads in order).
    out["warnings"].sort(key=lambda w: _WARNING_SEVERITY.get(w.get("event"), 9))
    if len(out["warnings"]) > 25:
        extra = len(out["warnings"]) - 25
        out["warnings"] = out["warnings"][:25] + [{"truncated": extra, "note": "see events.jsonl"}]
    return out


def run_overview(cal: Any, trigger: str) -> dict[str, Any]:
    stages = cal.calib.get("stages") or {}
    done = [k for k, v in stages.items() if (v or {}).get("status") == "done"]
    elapsed = None
    if cal._run_started_monotonic is not None:
        elapsed = round(time.monotonic() - cal._run_started_monotonic, 1)
    return {
        "run": cal.ctx.root.name,
        "flow": cal.calib.get("flow"),
        "mode": cal.mode,
        "content_mode": getattr(cal, "content_mode", cal.mode),
        "target": cal.target_name,
        "phase": cal.runlog.phase if cal.runlog else None,
        "stage": trigger,
        "stages_done": len(done),
        "completed": done,
        "elapsed_s": elapsed,
        # The identity MHC profile enter-neutral associated (what the raw reads measure
        # THROUGH) — None before enter-neutral / in flows that keep the user's stack.
        "neutral_profile": cal.calib.get("neutral_profile"),
        # Flows that keep the installed MHC: the registry cross-check the HDR peak pin rests on
        # (pin_nits / matches / reason) — None for flows that build their own MHC.
        "installed_stack": cal.calib.get("installed_stack"),
        # The user's viewing layers captured before the first read (what is OFF for the run
        # and will be restored at the end) — or why they could not be handled.
        "viewing_layers": cal.calib.get("viewing_layers"),
        # The HDR target peak the run is bounding + scoring against right now (re-pinned to the
        # MHC's cap after a capped build) and where it came from.
        "hdr_peak": _hdr_peak_summary(cal.calib.get("hdr_target")),
        # Per measured stage: the thermal-alignment verdict (choice / who decided / drift span).
        "thermal_align": {k: {kk: v.get(kk) for kk in ("choice", "decided_by")}
                          | {"span_x": ((v.get("evidence") or {}).get("track") or {}).get("span_x"),
                             "significant": (v.get("evidence") or {}).get("significant")}
                          for k, v in (cal.calib.get("thermal_align") or {}).items()
                          if isinstance(v, dict)} or None,
    }


def _hdr_peak_summary(hdr: Any) -> Optional[dict[str, Any]]:
    if not isinstance(hdr, dict):
        return None
    peak = (hdr.get("provenance") or {}).get("peak") or {}
    return {"peak_nits": hdr.get("peak_nits"), "source": peak.get("source"),
            "resolved_peak_nits": peak.get("resolved_peak_nits")}


def events_since_last_checkin(cal: Any) -> dict[str, int]:
    """Per-event-name counts emitted since the previous check-in (anomalies, seams, reads,
    optimizer iterations, …) — the spine delta, computed from the RunLog tally, no disk read."""
    cur = cal.runlog.tally if cal.runlog else {}
    prev = cal._last_checkin_tally or {}
    return {name: cur[name] - prev.get(name, 0)
            for name in cur if cur[name] - prev.get(name, 0) > 0}


def latest_checkin_metrics(cal: Any) -> dict[str, Any]:
    out: dict[str, Any] = {}
    if cal._last_scored:
        out["last_scored"] = cal._last_scored
    if cal._last_optimizer:
        out["optimizer"] = cal._last_optimizer
    if cal._last_refine:
        out["refine"] = cal._last_refine
    if cal._last_bookend_drift:
        out["bookend_drift"] = {
            k: cal._last_bookend_drift.get(k)
            for k in ("available", "role", "metric", "max_delta_de", "p95_delta_de",
                      "mean_delta_de", "threshold", "unique_signals", "witness_source",
                      "remeasured_bookend_patches")
            if k in cal._last_bookend_drift
        }
    return out
