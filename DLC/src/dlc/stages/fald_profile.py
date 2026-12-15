"""Stage tool — fald-profile: the user-facing FALD (mini-LED local dimming) panel profiling flow.

One meter spot, ≈ 40 minutes (≈ 21 of them reads on the PA32; --express ≈ 16 min of reads, an SDR run with --inherit
≈ 9 — preflight's metrics.plan has the run's own estimate), no camera. Produces the panel parameter file the DesktopLUT FALD
compensation layer loads (``<short_name>_fald_panel.bin``) and a verify scorecard for it on this unit.

Phases (each invocation runs ONE phase and emits ONE StageResult — every phase boundary is a seam
the overseeing LLM judges before invoking the next; long phases stream ``check_in`` evidence packets
into the run's ``events.jsonl`` and honour ``control.json`` cancel):

  preflight   --zones COLSxROWS is required (no default). Pipe + monitor geometry + colour space (HDR or
              ACM SDR); panel class (seam fald_profile:panel_class: OLED / no local dimming on record / an
              edge-lit zone grid) + the exported lattice (refused when the loader would refuse it; any pitch
              fits since 2026-10-19 — fractional), both before anything is entered or shown; ENTER the native
              state (calibration.enter + identity MHC) and refuse if any DesktopLUT layer is still on. Seams are
              answered with --decide KEY=abort|proceed[=REASON]. --express (thinned plans, remembered by the
              run), --inherit RUN_DIR (an SDR run of a profiled display: sensor, K_true, aperture, tmin from
              that run — register / grid / leak skipped, drive without its dark patterns),
              --write-identity-panel PATH (an identity panel file for this geometry)
  register    transport check; meter self-registration (sensor px); meter floor
  grid        origin-phase check of the spec zone grid (evidence: step position vs the spec boundary)
  drive       white / primaries / flat sweep (SDR gamma) / drive curve / area / hole / peak windows
  leak        code-0 leak profile in four directions + diagonals (K_true)
  rings       grey rings (the compensation error) — Stage B data + held-out levels
  fit         Stage A + Stage B (+ optional knots) fit → params JSON; held-out report
  heldout     predictions FROZEN to disk, then the never-fitted patterns are read and scored
  export      ``.bin`` for the shader + the fit JSON into results/
  verify      the H1 acceptance recipe on this unit: OFF / identity / ON at flats + rings (resumable)
  restore     leave calibration mode (restore the user's stack), layer off, black

Run (DLC root, daemon up in the run's mode with --stdin, HDR: --bit-depth 10):
  python -m dlc.stages.fald_profile --phase preflight --monitor 0 --mode HDR --zones 48x48 --diagonal-in 32 \\
      --meter 1950,1110 --dogegen-server 127.0.0.1:28930
  python -m dlc.stages.fald_profile --phase register --run runs/<dir>        (then grid, drive, leak, rings,
                                                                             fit, heldout, export, verify, restore)
``--simulate`` drives a synthetic panel (hidden parameters + read noise) and the in-process
DesktopLUT simulator, so the whole chain runs in CI.
"""
from __future__ import annotations

import json
import math
import sys
import time
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Callable, Optional

from .. import neutral_audit
from ..events import EventWriter
from ..paths import atomic_write_text
from ..profiles import default_dummy_icc, resolve_profile_path
from ..runs import RunContext
from ..stage import StageResult
from . import _common

STAGE = "fald-profile"


def _check_in(events: EventWriter, **data: Any) -> None:
    """§12 evidence packet (tier digest, event check_in — what the dashboard/digest project). Emit-only."""
    events.write("INFO", STAGE, "check_in", tier="digest", **data)


def _anomaly(events: EventWriter, **data: Any) -> None:
    events.write("WARN", STAGE, "anomaly", tier="digest", **data)
PHASES = ("preflight", "aid", "register", "grid", "drive", "leak", "rings", "augment", "fit", "heldout", "export", "verify", "restore")
MEASURE_PHASES = ("register", "grid", "drive", "leak", "rings", "augment", "heldout", "verify")
CHECKIN_EVERY_S = 180.0                 # wall-clock check-in cadence inside a measuring phase
CHECKIN_FRACTIONS = (0.25, 0.5, 0.75)   # plus progress check-ins (short phases never go dark)
FLOOR_SNR = 3.0

# Layer-OFF reads (hardening 2026-09-15). SDR evidence: OFF − identity jumps are quantised and repeat (+2.62 % seven
# times at 5 nits ≈ 0.71 of an 8-bit code step, +4.1…6.6 % at 0.52 nit), never on identity / ON reads, and every OFF
# read already started ≥ 3.1 s after the toggle — a bimodal "overlay asleep" display path, not an unfinished
# transition. So every state switch waits for state.get → overlay.awake to reach what the read needs (OFF = asleep,
# identity / ON = awake), OFF / identity alternate their order per pattern, and an OFF/ID outlier is re-read.
OVERLAY_TIMEOUT_S = 5.0
OVERLAY_DWELL_S = 0.5
OVERLAY_POLL_S = 0.1
OVERLAY_OLD_BUILD_WAIT_S = 3.0          # a build without overlay.awake: a fixed wait after a switch
OVERLAY_TIMEOUT_STREAK = 3              # after this many consecutive timeouts for a state …
OVERLAY_SHORT_TIMEOUT_S = 1.0           # … its wait shortens to this
BIMODAL_MIN_FRAC = 0.01                 # |OFF/ID − 1 − the level's running median| above max(1 %, 4·MAD) → re-read
BIMODAL_MAD_K = 4.0
BIMODAL_MIN_HISTORY = 3                 # reads of that level before the test applies
REREAD_CAP_FRAC = 0.10                  # at most 10 % of the patterns are re-read
DRIFT_WARN_FRAC = 0.03                  # a reference and its _end twin further apart: a drift warning
DRIFT_HIGH_FRAC = 0.08                  # reference_drift is high above this, or when ≥ DRIFT_HIGH_COUNT references drift
DRIFT_HIGH_COUNT = 3
NO_READ_HIGH_FRAC = 0.02                # no_read is high above this share of missing reads, or when a reference is missing


# ----------------------------------------------------------------------------- helpers
def _state(ctx: RunContext) -> dict[str, Any]:
    st = _common.load_dlc_state(ctx)
    st.setdefault("fald", {"phases": {}})
    return st


def _save(ctx: RunContext, st: dict[str, Any]) -> None:
    _common.save_dlc_state(ctx, st)


def _out_dir(ctx: RunContext) -> Path:
    d = ctx.root / "fald"
    d.mkdir(parents=True, exist_ok=True)
    return d


def _geometry(st: dict[str, Any]):
    from ..fald.profile import PanelGeometry
    g = st["fald"].get("geometry")
    if not g:
        raise RuntimeError("no panel geometry in the run record — run --phase preflight first")
    kw = dict(g)
    kw["meter"] = tuple(kw["meter"])
    kw["body_mm"] = tuple(kw.get("body_mm", (37.0, 65.0)))
    return PanelGeometry(**kw)


def _cancel_requested(ctx: RunContext) -> bool:
    p = ctx.root / "control.json"
    try:
        return p.exists() and json.loads(p.read_text(encoding="utf-8")).get("action") == "cancel"
    except (OSError, ValueError):
        return False


def _reads_from_file(path: Path) -> dict:
    from ..fald.profile import Read
    raw = json.loads(path.read_text(encoding="utf-8"))
    return {r["name"]: Read(r["name"], tuple(r["xyz"]) if r["xyz"] else None, r.get("t_read_s", 0.0), r.get("error"), r.get("t"))
            for r in raw["reads"]}


def _patterns_from_file(path: Path) -> list:
    from ..fald.profile import Pattern
    raw = json.loads(path.read_text(encoding="utf-8"))
    return [Pattern(p["name"], p["group"], [(tuple(c), tuple(g)) for c, g in p["shapes"]], tuple(p["field"]), p["kind"],
                    p.get("ref"), p.get("note", ""), p.get("meta", {})) for p in raw["patterns"]]


def _phase_file(ctx: RunContext, phase: str) -> Path:
    return _out_dir(ctx) / f"{phase}.json"


def _unstamped_phase_files(ctx: RunContext) -> list[str]:
    """Measured phase files (patterns + reads) that carry no ``meter`` stamp — written by a build before the stamp, so
    the sensor position they were read at is only known from the run record (``legacy_meter``). register.json is
    excluded: it is rewritten by every registration."""
    d = ctx.root / "fald"
    out = []
    if not d.is_dir():
        return out
    for f in sorted(d.glob("*.json")):
        if f.stem == "register":
            continue
        try:
            raw = json.loads(f.read_text(encoding="utf-8"))
        except (OSError, ValueError):
            continue
        if isinstance(raw, dict) and "patterns" in raw and "reads" in raw and not raw.get("meter"):
            out.append(f.name)
    return out


def _pending_anomaly(st: dict[str, Any], code: str, detail: str, severity: str = "medium") -> None:
    """An anomaly raised by a helper without the StageResult (``_collect_items``); ``build`` moves it onto the result."""
    st["fald"].setdefault("_pending_anomalies", []).append([code, detail, severity])


def _pending_metric(st: dict[str, Any], key: str, value: Any) -> None:
    """A metric computed by a helper without the StageResult; ``build`` moves it into ``result.metrics``."""
    st["fald"].setdefault("_pending_metrics", {})[key] = value


def _judge_on_high(phase: str, result: StageResult) -> None:
    """Any HIGH anomaly turns the phase's advisory verdict into ``judge_<phase>`` (design law: a non-trivial state is the
    LLM's to judge, never a benign default the next invocation follows)."""
    high = sorted({a.code for a in result.anomalies if a.severity == "high"})
    verdict = (result.advice or {}).get("default_policy_verdict")
    if not high or not verdict or str(verdict).startswith("judge_"):
        return
    result.advice["default_policy_verdict"] = f"judge_{phase}"
    result.advice["overridden_verdict"] = verdict
    result.advice.setdefault("reasons", []).insert(0, f"high-severity anomalies {high}: judge them before `{verdict}`")


# ----------------------------------------------------------------------------- overlay path (layer OFF / identity / ON)
class VirtualClock:
    """``--simulate``: sleeps advance a virtual clock instead of the wall, so the overlay wait keeps its timeout
    semantics without slowing CI."""

    def __init__(self) -> None:
        self.t = 0.0

    def sleep(self, seconds: float) -> None:
        self.t += max(0.0, float(seconds))

    def now(self) -> float:
        return self.t


def wait_overlay(ctl, want_awake: bool, timeout_s: float = OVERLAY_TIMEOUT_S, min_dwell_s: float = OVERLAY_DWELL_S,
                 poll_s: float = OVERLAY_POLL_S, *, sleep: Callable[[float], None] = time.sleep,
                 clock: Callable[[], float] = time.monotonic, old_build_wait_s: float = OVERLAY_OLD_BUILD_WAIT_S) -> dict[str, Any]:
    """Poll ``state.get`` → ``overlay.awake`` until it equals ``want_awake``, then dwell ``min_dwell_s``.

    Returns ``{ok, want_awake, awake, polls, waited_s[, reason]}``: ``ok`` True = reached; False = still in the other
    state after ``timeout_s`` (another layer / monitor / analysis keeps the overlay awake, or the layer cannot run);
    None = the build does not report ``overlay.awake`` (before 2026-09-13) or state.get failed — a fixed
    ``old_build_wait_s`` wait was done instead."""
    t0 = clock()
    polls = 0
    while True:
        polls += 1
        try:
            ov: Any = (ctl.state() or {}).get("overlay")
        except Exception as exc:  # noqa: BLE001 - evidence, the caller decides
            ov = exc
        if not isinstance(ov, dict) or "awake" not in ov:
            if old_build_wait_s > 0:
                sleep(old_build_wait_s)
            why = (f"state.get failed ({type(ov).__name__}: {ov})" if isinstance(ov, Exception)
                   else "state.get reports no overlay.awake (a DesktopLUT build before 2026-09-13)")
            return {"ok": None, "want_awake": want_awake, "awake": None, "polls": polls, "waited_s": round(clock() - t0, 2),
                    "reason": f"{why}: fixed {old_build_wait_s:g} s wait"}
        awake = bool(ov["awake"])
        if awake == want_awake:
            if min_dwell_s > 0:
                sleep(min_dwell_s)
            return {"ok": True, "want_awake": want_awake, "awake": awake, "polls": polls, "waited_s": round(clock() - t0, 2)}
        if clock() - t0 >= timeout_s:
            return {"ok": False, "want_awake": want_awake, "awake": awake, "polls": polls, "waited_s": round(clock() - t0, 2),
                    "reason": f"overlay still {'awake' if awake else 'asleep'} after {timeout_s:g} s"}
        sleep(poll_s)


# the hook's answers that mean the FALD panel file it holds for a display / mode will not run (state.get hook.fald_panels
# status) and those still in flight (a live delivery not applied yet: wait)
HOOK_PANEL_BAD = ("refused", "build_failed", "no_ack")
HOOK_PANEL_PENDING = ("delivered", "ingested")


def hook_renders(state: Any) -> bool:
    """True when DesktopLUT is configured for DWM hook mode (state.get ``overlay.dwm_hook_mode is True``): the
    FALD layer then runs INSIDE the hook (builds from 2026-10) and the overlay stays asleep whatever the layer does, so
    ``overlay.awake`` says nothing about it — even while the hook is mid-re-injection (wait_hook_fald reports
    'the DWM hook is not active' cleanly rather than falling back to a false overlay_never_woke). A build that does
    not report ``dwm_hook_mode`` is taken as the overlay path (its FALD layer ran there only)."""
    if not isinstance(state, dict):
        return False
    ov = state.get("overlay") or {}
    return bool(isinstance(ov, dict) and ov.get("dwm_hook_mode") is True)


def hook_fald_evidence(state: dict[str, Any], monitor: int, mode: str, pos: Optional[tuple[int, int]] = None) -> dict[str, Any]:
    """What state.get says about the FALD layer of ``monitor:mode`` in the DWM hook: ``{hook_active, fald, refusal,
    governor, panel}`` — the layer switch, ``fald_refusal`` (the render path's / host's reason it cannot run, "none"; absent
    on builds before 2026-12-15), ``fald_core_governor.state`` (a report from the path that ran the layer; "unknown" = no
    run yet; absent on builds before 2026-10-23) and the status of the panel file the hook holds for the display
    (hook.fald_panels, matched by mode and — when known — the display's left / top; None = no entry reported)."""
    hook = state.get("hook") or {}
    layer = (state.get("layers") or {}).get(f"{monitor}:{mode}") or {}
    gov = layer.get("fald_core_governor")
    panel = None
    entries = [e for e in (hook.get("fald_panels") or []) if isinstance(e, dict) and str(e.get("mode", "")).upper() == mode]
    if pos is not None:
        entries = [e for e in entries if (e.get("left"), e.get("top")) == pos]
    if entries:
        panel = str(entries[0].get("status") or "")
    return {"hook_active": bool(hook.get("active")), "fald": bool(layer.get("fald")),
            "refusal": layer.get("fald_refusal"),
            "governor": (gov.get("state") if isinstance(gov, dict) else None) if gov is not None else None,
            "governor_reported": gov is not None, "panel": panel}


def wait_hook_fald(ctl, monitor: int, mode: str, want_on: bool, timeout_s: float = OVERLAY_TIMEOUT_S,
                   min_dwell_s: float = OVERLAY_DWELL_S, poll_s: float = OVERLAY_POLL_S, *,
                   sleep: Callable[[float], None] = time.sleep, clock: Callable[[], float] = time.monotonic,
                   pos: Optional[tuple[int, int]] = None) -> dict[str, Any]:
    """The hook path's twin of :func:`wait_overlay`: poll ``state.get`` until the DWM hook's FALD layer for
    ``monitor:mode`` is in the wanted state, then dwell ``min_dwell_s``. ON (identity / ON reads) = the hook active, the
    layer switched on, no ``fald_refusal``, the panel file the hook holds for the display applied / staged (not refused,
    unbuildable, unanswered or still in flight) and a governor report from the run (not "unknown"); OFF = the layer
    switched off. Same return shape as :func:`wait_overlay` (``awake`` None, ``path`` "hook", ``evidence`` = the last
    :func:`hook_fald_evidence`); ``ok`` None = this build reports neither the panel status nor the governor: the layer's
    activation cannot be verified (a fixed dwell instead)."""
    t0 = clock()
    polls = 0
    ev: dict[str, Any] = {}
    while True:
        polls += 1
        why = None
        try:
            ev = hook_fald_evidence(ctl.call("state.get", {}) or {}, monitor, mode, pos)
        except Exception as exc:  # noqa: BLE001 - evidence, the caller decides
            ev, why = {}, f"state.get failed ({type(exc).__name__}: {exc})"
        if why is None and not want_on:
            if not ev["fald"]:
                if min_dwell_s > 0:
                    sleep(min_dwell_s)
                return {"ok": True, "want_awake": False, "awake": None, "path": "hook", "polls": polls,
                        "waited_s": round(clock() - t0, 2), "evidence": ev}
            why = "the FALD layer is still switched on"
        elif why is None:
            refusal = ev.get("refusal")
            if not ev["hook_active"]:
                why = "the DWM hook is not active"
            elif not ev["fald"]:
                why = "the FALD layer is not switched on"
            elif refusal not in (None, "", "none"):
                why = f"the FALD layer refuses to run (fald_refusal {refusal})"
            elif ev["panel"] in HOOK_PANEL_BAD:
                why = f"the hook's panel file for this display is {ev['panel']}"
            elif ev["panel"] in HOOK_PANEL_PENDING:
                why = f"the hook's panel file for this display is still {ev['panel']} (not applied yet)"
            elif ev["governor_reported"] and ev["governor"] in (None, "", "unknown"):
                why = "no run of the FALD layer reported by the hook yet (fald_core_governor unknown)"
            elif ev["panel"] is None and not ev["governor_reported"]:
                if min_dwell_s > 0:
                    sleep(max(min_dwell_s, OVERLAY_OLD_BUILD_WAIT_S))
                return {"ok": None, "want_awake": True, "awake": None, "path": "hook", "polls": polls,
                        "waited_s": round(clock() - t0, 2), "evidence": ev,
                        "reason": "hook mode: this build reports neither hook.fald_panels nor fald_core_governor — the "
                                  "FALD layer's activation in the hook is unverifiable (fixed wait)"}
            else:
                if min_dwell_s > 0:
                    sleep(min_dwell_s)
                return {"ok": True, "want_awake": True, "awake": None, "path": "hook", "polls": polls,
                        "waited_s": round(clock() - t0, 2), "evidence": ev}
        if clock() - t0 >= timeout_s:
            return {"ok": False, "want_awake": want_on, "awake": None, "path": "hook", "polls": polls,
                    "waited_s": round(clock() - t0, 2), "evidence": ev,
                    "reason": f"hook mode: {why} after {timeout_s:g} s"}
        sleep(poll_s)


class OverlayTracker:
    """The FALD layer state of a phase that reads the same pattern OFF / identity (debug 4) / ON: switches only on a
    change, then waits for the path the read needs — every read, so a path that flips back mid-phase is caught too — and
    keeps the evidence for the phase file and the anomalies. Overlay path: OFF = the overlay asleep, identity / ON =
    awake. DWM-hook path (:func:`hook_renders`; the layer runs inside the hook, the overlay sleeps either way): the hook's
    own report of the layer (:func:`wait_hook_fald`) — never a false ``overlay_never_woke``."""

    def __init__(self, s: "Session", monitor: int, mode: str) -> None:
        self.s, self.monitor, self.mode = s, monitor, mode
        self.current: Optional[str] = None
        self.waits: dict[str, dict[str, Any]] = {}
        self.reasons: list[str] = []
        self.hook_mode = False
        self.hook_pos: Optional[tuple[int, int]] = None
        self.last_evidence: Optional[dict[str, Any]] = None
        self._detect_path()
        # the temporal drive state (runtime.fald_temporal, 2026-09-17) is a persisted setting the owner may leave on
        # after an A/B: identity / ON reads must see the HW-validated STATELESS layer (a filter crossfades every
        # pattern change for 5 tau, and the fit would characterise the filter). Forced off here, restored by `restore()`.
        self.temporal_saved: Optional[dict[str, Any]] = None
        self.temporal_note: Optional[str] = None
        self._force_temporal_off()
        # starfield balancing (runtime.fald_starfield, 2026-09-19, work guide S1) is a persisted setting too, and it
        # CHANGES the content on purpose (it pulls sparse highlights toward their neighbourhood's level): identity / ON
        # reads of a pattern with small bright features would measure the balanced frame, not the requested one.
        # Forced off here, restored by `restore()`.
        self.starfield_saved: Optional[dict[str, Any]] = None
        self.starfield_note: Optional[str] = None
        self._force_starfield_off()

    def _detect_path(self) -> None:
        ctl = self.s.controller
        try:
            self.hook_mode = hook_renders(ctl.call("state.get", {}))
        except Exception:  # noqa: BLE001 - the waits record a failing state.get on their own
            self.hook_mode = False
        if not self.hook_mode:
            return
        try:                                       # the display's desktop position: hook.fald_panels is keyed by it
            qm = getattr(ctl, "query_monitors", None)
            mons = ((qm() if callable(qm) else ctl.call("query_monitors", {})) or {}).get("monitors") or []
            mon = next((m for m in mons if m.get("index") == self.monitor), None)
            rect = (mon or {}).get("rect") or {}
            if "x" in rect and "y" in rect:
                self.hook_pos = (int(rect["x"]), int(rect["y"]))
        except Exception:  # noqa: BLE001 - matched by mode alone then
            self.hook_pos = None

    def _force_temporal_off(self) -> None:
        ctl = self.s.controller
        try:
            layers = (ctl.call("state.get", {}).get("layers") or {}).get(f"{self.monitor}:{self.mode}") or {}
        except Exception as exc:  # noqa: BLE001
            self.temporal_note = f"state.get failed ({exc}): temporal drive state unknown"
            return
        if "fald_temporal_mode" not in layers:
            self.temporal_note = "build without runtime.fald_temporal (pre-2026-09-17): no temporal drive state"
            return
        # (fald_tau_rise_ms / fald_tau_fall_ms / fald_delay_frames went with the first-order modes 1 / 2, 2026-11-12: a
        # report is a record only — the restore below never sends them)
        saved = {"temporal_mode": int(layers.get("fald_temporal_mode", 0))}
        # the panel clock (temporal mode 3, 2026-09-20, work guide C13) — any mode != 0 is forced off — carries two more
        # persisted values (absent on older builds)
        if "fald_temporal_closure" in layers:
            saved["closure"] = float(layers["fald_temporal_closure"])
        if "fald_temporal_parity" in layers:
            saved["parity"] = int(layers["fald_temporal_parity"])
        self.temporal_saved = saved
        if saved["temporal_mode"] != 0:
            try:
                ctl.call("runtime.fald_temporal", {"monitor": self.monitor, "mode": self.mode, "temporal_mode": 0})
                self.temporal_note = f"temporal drive state was ON ({saved}) — forced OFF for the reads, restored after"
            except Exception as exc:  # noqa: BLE001
                self.temporal_note = f"temporal drive state is ON ({saved}) and runtime.fald_temporal refused ({exc}): reads go through the filter"
                self.temporal_saved = None

    def _force_starfield_off(self) -> None:
        ctl = self.s.controller
        try:
            layers = (ctl.call("state.get", {}).get("layers") or {}).get(f"{self.monitor}:{self.mode}") or {}
        except Exception as exc:  # noqa: BLE001
            self.starfield_note = f"state.get failed ({exc}): starfield balancing unknown"
            return
        if "fald_starfield" not in layers:
            self.starfield_note = "build without runtime.fald_starfield (pre-2026-09-19): no starfield balancing"
            return
        saved = {"enabled": bool(layers.get("fald_starfield", False))}
        saved.update({k[len("fald_star_"):]: layers[k] for k in sorted(layers) if k.startswith("fald_star_")})
        self.starfield_saved = saved
        if saved["enabled"]:
            try:
                ctl.call("runtime.fald_starfield", {"monitor": self.monitor, "mode": self.mode, "enabled": False})
                self.starfield_note = f"starfield balancing was ON ({saved}) — forced OFF for the reads, restored after"
            except Exception as exc:  # noqa: BLE001
                self.starfield_note = (f"starfield balancing is ON ({saved}) and runtime.fald_starfield refused ({exc}): "
                                       "reads go through the balancing")
                self.starfield_saved = None

    def restore(self) -> None:
        """Put the owner's temporal drive state and starfield balancing back (no-op when off or unknown)."""
        if self.starfield_saved and self.starfield_saved.get("enabled"):
            try:
                self.s.controller.call("runtime.fald_starfield", {"monitor": self.monitor, "mode": self.mode, "enabled": True})
            except Exception as exc:  # noqa: BLE001
                self.reasons.append(f"starfield balancing NOT restored ({exc}): re-enable it by hand")
        if self.temporal_saved and self.temporal_saved.get("temporal_mode", 0) != 0:
            try:
                # forcing off changed the mode only; the panel clock's closure / parity ride along so the restore is the
                # owner's full state even if something re-set them meanwhile (keys a build does not report are not sent)
                extra = {k: self.temporal_saved[k] for k in ("closure", "parity") if k in self.temporal_saved}
                self.s.controller.call("runtime.fald_temporal", {"monitor": self.monitor, "mode": self.mode,
                                                                  "temporal_mode": self.temporal_saved["temporal_mode"], **extra})
            except Exception as exc:  # noqa: BLE001
                self.reasons.append(f"temporal drive state NOT restored ({exc}): re-enable it by hand")

    def set(self, state: str) -> dict[str, Any]:
        ctl = self.s.controller
        changed = state != self.current
        if changed:
            if state == "off":
                ctl.set_layers(self.monitor, self.mode, fald=False)
            else:
                ctl.call("runtime.fald_debug", {"monitor": self.monitor, "mode": self.mode, "debug_mode": 4 if state == "id" else 0})
                ctl.set_layers(self.monitor, self.mode, fald=True)
            self.current = state
        rec = self.waits.setdefault(state, {"n": 0, "polls": 0, "max_waited_s": 0.0, "timeouts": 0, "unknown": 0, "_streak": 0})
        # a path that never reaches the state (something else keeps the overlay awake) would cost the full timeout on
        # every read: after OVERLAY_TIMEOUT_STREAK consecutive timeouts the wait shortens (the evidence is already in)
        timeout = OVERLAY_TIMEOUT_S if rec["_streak"] < OVERLAY_TIMEOUT_STREAK else OVERLAY_SHORT_TIMEOUT_S
        if self.hook_mode:
            w = wait_hook_fald(ctl, self.monitor, self.mode, state != "off", timeout_s=timeout,
                               min_dwell_s=OVERLAY_DWELL_S if changed else 0.0, sleep=self.s.sleep, clock=self.s.now,
                               pos=self.hook_pos)
            self.last_evidence = w.get("evidence")
        else:
            w = wait_overlay(ctl, state != "off", timeout_s=timeout, min_dwell_s=OVERLAY_DWELL_S if changed else 0.0,
                             sleep=self.s.sleep, clock=self.s.now, old_build_wait_s=OVERLAY_OLD_BUILD_WAIT_S if changed else 0.0)
        rec["n"] += 1
        rec["polls"] += w["polls"]
        rec["max_waited_s"] = max(rec["max_waited_s"], float(w["waited_s"]))
        rec["_streak"] = rec["_streak"] + 1 if w["ok"] is False else 0
        if w["ok"] is False:
            rec["timeouts"] += 1
        elif w["ok"] is None:
            rec["unknown"] += 1
        if w.get("reason") and w["reason"] not in self.reasons:
            self.reasons.append(w["reason"])
        return w

    def off_overlay(self) -> Optional[str]:
        off = self.waits.get("off")
        if not off:
            return None
        if self.hook_mode:                         # OFF reads through the DWM hook (the overlay sleeps in hook mode)
            return "hook"
        return "awake" if off["timeouts"] else ("unknown" if off["unknown"] else "asleep")

    def summary(self) -> dict[str, dict[str, Any]]:
        return {st: {k: v for k, v in rec.items() if not k.startswith("_")} for st, rec in self.waits.items()}

    def file_meta(self) -> dict[str, Any]:
        return {"off_overlay": self.off_overlay(), "overlay_wait": self.summary(),
                "render_path": "hook" if self.hook_mode else "overlay",
                "temporal_forced_off": bool(self.temporal_saved and self.temporal_saved.get("temporal_mode", 0) != 0),
                "temporal_saved": self.temporal_saved, "temporal_note": self.temporal_note,
                "starfield_forced_off": bool(self.starfield_saved and self.starfield_saved.get("enabled")),
                "starfield_saved": self.starfield_saved, "starfield_note": self.starfield_note}

    def report(self, result: StageResult, phase: str) -> None:
        result.metrics["render_path"] = "hook" if self.hook_mode else "overlay"
        if self.hook_mode:
            self._report_hook(result, phase)
        else:
            self._report_overlay(result, phase)
        self._report_settings(result, phase)
        result.metrics["overlay_wait"] = self.summary()
        result.metrics["off_overlay"] = self.off_overlay()

    def _report_hook(self, result: StageResult, phase: str) -> None:
        off = self.waits.get("off") or {}
        if off.get("timeouts"):
            result.anomaly("fald_hook_layer_stuck_on", f"{phase}: {off['timeouts']} of {off['n']} layer-OFF reads were taken "
                           f"while state.get still reported the FALD layer ON after {OVERLAY_TIMEOUT_S:g} s (DWM-hook path): "
                           "those OFF reads may be ON reads", "high")
        on = [st for st in ("id", "on") if (self.waits.get(st) or {}).get("timeouts")]
        if on:
            hook_reasons = [r for r in self.reasons if r.startswith("hook mode:")]
            result.anomaly("fald_hook_not_running", f"{phase}: the DWM hook never reported the FALD layer running ({on}): "
                           f"{'; '.join(hook_reasons) or 'no reason reported'} — those reads are NOT identity / ON reads "
                           f"(last evidence {self.last_evidence})", "high")
        if any((w or {}).get("unknown") for w in self.waits.values()):
            result.note(f"{phase}: FALD layer state in the DWM hook unverifiable — {'; '.join(self.reasons)}")

    def _report_overlay(self, result: StageResult, phase: str) -> None:
        off = self.waits.get("off") or {}
        if off.get("timeouts"):
            result.anomaly("overlay_never_slept", f"{phase}: {off['timeouts']} of {off['n']} layer-OFF reads were taken with the overlay "
                           f"still AWAKE after {OVERLAY_TIMEOUT_S:g} s (the file is tagged off_overlay: awake) — another layer, "
                           "monitor, cube or the analysis view keeps it awake; those OFF reads are the awake path, not the "
                           "native one", "medium")
        on = [st for st in ("id", "on") if (self.waits.get(st) or {}).get("timeouts")]
        if on:
            result.anomaly("overlay_never_woke", f"{phase}: the overlay stayed ASLEEP with the FALD layer on ({on}) — the layer is not "
                           "running (panel file refused for this mode/path, shaders not ready): those reads are NOT identity / "
                           "ON reads", "high")
        if any((w or {}).get("unknown") for w in self.waits.values()):
            result.note(f"{phase}: overlay state unverifiable — {'; '.join(self.reasons)}")

    def _report_settings(self, result: StageResult, phase: str) -> None:
        if self.temporal_note:
            if "refused" in self.temporal_note or "temporal drive state NOT restored" in " ".join(self.reasons):
                result.anomaly("temporal_state", f"{phase}: {self.temporal_note}; {'; '.join(r for r in self.reasons if 'temporal' in r)}", "high")
            else:
                result.note(f"{phase}: {self.temporal_note}")
        if self.starfield_note:
            if "refused" in self.starfield_note or "starfield balancing NOT restored" in " ".join(self.reasons):
                result.anomaly("starfield_state", f"{phase}: {self.starfield_note}; {'; '.join(r for r in self.reasons if 'starfield' in r)}", "high")
            else:
                result.note(f"{phase}: {self.starfield_note}")


# ----------------------------------------------------------------------------- session (reader + controller)
@dataclass
class Session:
    args: Any
    ctx: RunContext
    st: dict[str, Any]
    controller: Any
    read: Callable[[str, list, tuple], tuple[Optional[tuple], float, Optional[str]]]
    events: EventWriter
    close: Callable[[], None]
    simulated: bool
    presenter: Any = None
    sleep: Callable[[float], None] = time.sleep          # overlay waits (a VirtualClock under --simulate)
    now: Callable[[], float] = time.monotonic


def _open_session(args, ctx: RunContext, st: dict[str, Any], *, need_meter: bool) -> Session:
    controller = _common.make_controller(args, ctx)
    events = EventWriter(ctx.events_path)
    vc = VirtualClock() if args.simulate else None
    timing = {"sleep": vc.sleep, "now": vc.now} if vc else {}
    if not need_meter:
        return Session(args, ctx, st, controller, lambda *a: (None, 0.0, "no meter in this phase"), events, lambda: None,
                       bool(args.simulate), **timing)
    if args.simulate:
        from ..fald.profile import SyntheticFaldPanel
        g = _geometry(st)
        panel = SyntheticFaldPanel.hidden(g)
        # the synthetic truth sits a few px off the NOMINAL meter so registration has something to find
        # (anchored on the nominal spot, not the registered one, so it does not drift per phase)
        nom = tuple(st["fald"].get("meter_nominal") or g.meter)
        truth_meter = (nom[0] + 6, nom[1] - 4)

        def read(label, shapes, field_code, settle_bump_s=0.0):
            t0 = time.time()
            xyz = panel.read(shapes, truth_meter)
            return xyz, time.time() - t0, None
        return Session(args, ctx, st, controller, read, events, lambda: None, True, **timing)
    # hardware: AUDIT-OR-REFUSE first (hard rule: any meter session on a DesktopLUT monitor checks the layers —
    # preflight's audit is hours old by the time a later phase runs), then profile → meter + presenter
    mode = str(st["fald"].get("mode") or args.mode)
    audit = neutral_audit.neutral_state_audit(controller, args.monitor, mode)
    on = list(audit.get("gui_layers_enabled") or [])
    if on:
        raise RuntimeError(f"REFUSING to open the meter: DesktopLUT layers ON for {audit.get('key')}: {on} — every "
                           "profiling read must see the native panel (re-run preflight, or switch them off)")
    from .. import calibration_profile as cp
    from ..argyll import Argyll, SpotreadRequest
    from ..calibrate import active_correction, correction_store_path
    from ..correction_store import CorrectionStore
    from ..fald.shapes import ShapesPresenter, make_shapes_reader
    from ..measure_loop import make_persistent_spotread_meter
    from ..measure_rgbw import resolve_spotread_instrument_port
    profile = cp.load_profile(getattr(args, "profile", None))
    argyll = Argyll(Path(profile.paths["argyll"]) / "spotread.exe")
    port, _info = resolve_spotread_instrument_port(argyll, profile.meter.argyll_port)
    store = CorrectionStore.load(correction_store_path(profile, Path.cwd()))
    ccmx = active_correction(profile, store, profile.display_for(args.monitor).name, mode)
    host, _, srv_port = str(args.dogegen_server or "127.0.0.1:28930").partition(":")
    presenter = ShapesPresenter(host or "127.0.0.1", int(srv_port or 28930), settle_seconds=float(args.settle))
    if not presenter.ping():
        raise RuntimeError(f"dogegen daemon not reachable at {host}:{srv_port} — start `python -m dlc.dogegen_server "
                           f"--mode {st['fald'].get('mode', args.mode)} --bit-depth {st['fald']['geometry']['bit_depth']} "
                           f"--stdin --monitor {args.monitor}`")
    meter = argyll.open_persistent(SpotreadRequest(port=port, ccmx_or_ccss=Path(ccmx) if ccmx else None))
    measure = make_persistent_spotread_meter(presenter=presenter, persistent=meter)
    read = make_shapes_reader(presenter, measure, int(st["fald"]["geometry"]["bit_depth"]))

    def close():
        try:
            presenter.paint([((0, 0, 0), (0.0, 0.0, 1.0, 1.0))])       # park dark
        except Exception:  # noqa: BLE001
            pass
        for c in (meter.close, presenter.close):
            try:
                c()
            except Exception:  # noqa: BLE001
                pass
    return Session(args, ctx, st, controller, read, events, close, False, presenter)


def _off_id_dev(pair: dict[str, Any], floor: float = 0.05) -> Optional[float]:
    """OFF/ID − 1 of one pattern's interleaved reads (None when either is missing or at the floor)."""
    off, idr = pair.get("off"), pair.get("id")
    if off is None or idr is None or off.y is None or idr.y is None or off.y <= floor or idr.y <= floor:
        return None
    return off.y / idr.y - 1.0


def _median_read(name: str, rds: list):
    """Component-wise median of several reads of one pattern in one state (a missing read is ignored)."""
    import numpy as np
    from ..fald.profile import Read
    ok = [r for r in rds if r.xyz is not None]
    if not ok:
        return rds[-1]
    xyz = tuple(float(v) for v in np.median([list(r.xyz) for r in ok], axis=0))
    return Read(name, xyz, round(sum(r.t_read_s for r in ok) / len(ok), 2), None)


def _read_anomalies(result: StageResult, phase: str, patterns: list, states: tuple, by_state: dict, warnings: list,
                    bimodal: list, reread_cap: int) -> None:
    """ONE StageResult anomaly per kind for the whole phase (the live events stay per read)."""
    drifts = [w for w in warnings if w["kind"] == "drift"]
    if drifts:
        worst = max(abs(w["frac"]) for w in drifts)
        refs = sorted({w["ref"] for w in drifts})
        sev = "high" if (worst > DRIFT_HIGH_FRAC or len(refs) >= DRIFT_HIGH_COUNT) else "medium"
        result.anomaly("reference_drift", f"{phase}: {len(drifts)} reference/_end pair(s) moved > {100 * DRIFT_WARN_FRAC:.0f} % over "
                       f"their block ({len(refs)} reference(s): {refs[:6]}), worst {100 * worst:+.1f} % — the ratios of those "
                       "blocks carry the drift (warm-up, ABL, a moved meter?)", sev)
    missing = [(st, name) for st in states for name, r in by_state[st].items() if r.xyz is None]
    if missing:
        total = sum(len(v) for v in by_state.values())
        referenced = {p.ref for p in patterns if p.ref}
        lost, half = set(), set()             # a reference with no usable read at all / one of its twin reads missing
        for st in states:
            sr = by_state[st]
            for ref in referenced:
                got = [n for n in (ref, ref + "_end") if n in sr and sr[n].xyz is not None]
                gone = [n for n in (ref, ref + "_end") if n in sr and sr[n].xyz is None]
                if gone and not got:
                    lost.add(ref if st is None else f"{ref} [{st}]")
                elif gone:
                    half.update(n if st is None else f"{n} [{st}]" for n in gone)
        frac = len(missing) / max(1, total)
        sev = "high" if (frac > NO_READ_HIGH_FRAC or lost) else "medium"
        result.anomaly("no_read", f"{phase}: {len(missing)} of {total} reads missing ({100 * frac:.1f} %)"
                       + (f"; references with NO read (every ratio on them is lost): {sorted(lost)}" if lost else "")
                       + (f"; reference twins missing (the other twin carries the ratio, without drift cancellation): {sorted(half)}"
                          if half else "")
                       + f"; e.g. {[f'{n} [{st}]' if st else n for st, n in missing[:5]]}", sev)
    if bimodal:
        reread = sum(1 for b in bimodal if b.get("reread"))
        result.anomaly("off_read_bimodal", f"{phase}: {len(bimodal)} pattern(s) whose OFF/identity ratio left its level's running "
                       f"median by more than max(1 %, 4·MAD) — {reread} re-read (cap {reread_cap}), all reads kept in the phase "
                       f"files ('rereads'); e.g. {[(b['name'], b['dev_pct'], b.get('rule')) for b in bimodal[:4]]}", "medium")


def _resumable_reads(path: Path, patterns: list, meter: list, key: Any) -> dict:
    """The reads an INCOMPLETE phase file at ``path`` already holds, when it is the same plan (pattern names, in order), read
    at the same sensor position and for the same ``resume_key`` (e.g. the panel file a verify reads through); else {}."""
    if not path.exists():
        return {}
    try:
        raw = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return {}
    if raw.get("complete") or [p.get("name") for p in raw.get("patterns") or []] != [p.name for p in patterns]:
        return {}
    if list(raw.get("meter") or []) != list(meter) or raw.get("resume_key") != key:
        return {}
    return {n: r for n, r in _reads_from_file(path).items() if r.xyz is not None}


def _run_patterns(s: Session, phase: str, patterns: list, result: StageResult, *, extra_per_read=None,
                  states: tuple = (None,), set_state: Optional[Callable[[Any], None]] = None,
                  file_meta: Optional[dict[str, Any]] = None, resume: bool = False, resume_key: Any = None,
                  stop: Optional[Callable[[], bool]] = None) -> dict:
    """Present + read every pattern; write the phase file (patterns + reads + the sensor position they were read at)
    incrementally; emit check-in evidence packets on cadence; honour cancel. Returns name → Read.

    ``states`` (e.g. ("off", "id")) reads every pattern once per state, INTERLEAVED (``set_state(state)`` before each
    read) with the order ALTERNATING per pattern (off,id / id,off: drift and the switch history cancel between them);
    the first state's reads go to ``<phase>.json``, the others to ``<phase>_<state>.json``, and the return value is
    then {state: {name: Read}}. With both "off" and "id", a pattern whose OFF/ID − 1 leaves its field level's running
    median by more than max(1 %, 4·MAD) is re-read in both states once (at most 10 % of the patterns): the pass
    consistent with the median is kept, else the median of both; every read stays in the files (``rereads``).
    ``file_meta`` (a dict the caller may keep updating) is merged into every file write. Every read carries its
    timestamp ``t`` (the drift correction interpolates the references in time).

    ``resume``: an INCOMPLETE set of phase files of the same plan, sensor position and ``resume_key`` (an interrupted
    run of this phase) is picked up — patterns read in every state are kept (``resumed`` in the metrics) and only the
    rest is read. ``stop()`` returning True ends the phase after the current pattern (files left incomplete, resumable)."""
    from ..fald.profile import Read, ref_means
    import numpy as np
    by_state: dict[Any, dict[str, Read]] = {st: {} for st in states}
    rereads: dict[Any, list] = {st: [] for st in states}
    reads = by_state[states[0]]
    paths = {st: _phase_file(s.ctx, phase if k == 0 else f"{phase}_{st}") for k, st in enumerate(states)}
    meter = list(s.st["fald"]["geometry"]["meter"])
    done: set[str] = set()
    if resume:
        prior = {st: _resumable_reads(paths[st], patterns, meter, resume_key) for st in states}
        done = {p.name for p in patterns if all(p.name in prior[st] for st in states)}
        for st in states:
            by_state[st].update({n: r for n, r in prior[st].items() if n in done})
        if done:
            result.metrics["resumed"] = len(done)
            result.action(f"{phase}: resumed an interrupted run — {len(done)} of {len(patterns)} patterns already read")
    t0 = time.time()
    last_ci = t0
    n = len(patterns)
    fired = set()
    warnings: list[dict[str, Any]] = []
    bimodal: list[dict[str, Any]] = []
    seq = 0
    dark_prev = False
    paired = "off" in states and "id" in states
    reread_cap = int(math.ceil(REREAD_CAP_FRAC * n)) if paired else 0
    n_reread = 0
    level_hist: dict[tuple, list[float]] = {}

    def flush(complete: bool = False):
        for st in states:
            body = {"phase": phase, "state": st, "complete": complete, "meter": meter, "resume_key": resume_key,
                    "patterns": [p.as_dict() for p in patterns], "reads": [r.as_dict() for r in by_state[st].values()]}
            body.update(file_meta or {})
            if rereads[st]:
                body["rereads"] = rereads[st]
            body["elapsed_s"] = round(time.time() - t0, 1)
            atomic_write_text(paths[st], json.dumps(body, indent=1, default=float))

    def checkin(trigger: str, i: int):
        nonlocal seq, last_ci
        seq += 1
        every = [r for sr in by_state.values() for r in sr.values()]           # all states, not just the first
        ys = [r.y for r in every if r.y is not None]
        _check_in(s.events, phase=phase, seq=seq, trigger=trigger, reads=len(every), of=n * len(states),
                  states=[st for st in states if st is not None] or None, rereads=n_reread,
                  elapsed_s=round(time.time() - t0, 1), last=patterns[i].name,
                  max_nits=max(ys) if ys else None, min_nits=min(ys) if ys else None,
                  warnings=warnings[-10:], warning_count=len(warnings))
        last_ci = time.time()

    def read_one(p, st, bump: float):
        if set_state is not None:
            set_state(st)
        label = p.name if st is None else f"{p.name} [{st}]"
        xyz, dt, err = s.read(label, p.shapes, p.field, bump)
        if xyz is None:
            xyz, dt, err = s.read(label, p.shapes, p.field, bump)             # one retry
        rd = Read(p.name, xyz, round(dt + bump, 2), err, round(time.time(), 3))
        print(f"   {label:<30} Y={rd.y if rd.y is not None else float('nan'):10.4f} nits  [{dt:4.1f}s] {p.note}", file=sys.stderr, flush=True)
        return rd

    def finish(complete: bool):
        flush(complete=complete)
        result.raw["warnings"] = warnings
        result.metrics["reads"] = sum(len(v) for v in by_state.values())
        if paired:
            result.metrics["rereads"] = n_reread
            result.raw["off_read_bimodal"] = bimodal
        outl: dict[str, list] = {}
        for st in states:
            lst: list = []
            oth = next((by_state[o] for o in states if o != st), None) if len(states) == 2 else None
            ref_means(patterns, by_state[st], other=oth, outliers=lst)
            if lst:
                outl["reads" if st is None else str(st)] = lst
        if outl:
            result.metrics["ref_outlier"] = outl
        _read_anomalies(result, phase, patterns, states, by_state, warnings, bimodal, reread_cap)

    for i, p in enumerate(patterns):
        if p.name in done:
            continue
        if _cancel_requested(s.ctx):
            result.fail("cancelled", f"control.json cancel honoured after {sum(len(v) for v in by_state.values())} reads")
            finish(complete=False)
            return by_state if len(states) > 1 else reads
        if stop is not None and stop():
            finish(complete=False)
            return by_state if len(states) > 1 else reads
        settle_bump = 2.0 if (p.field == (0, 0, 0) and not dark_prev) else 0.0   # zone decay after bright content
        dark_prev = p.field == (0, 0, 0)
        order = states if (len(states) == 1 or i % 2 == 0) else tuple(reversed(states))
        got = {st: read_one(p, st, settle_bump if k == 0 else 0.0) for k, st in enumerate(order)}
        if paired:
            dev = _off_id_dev(got)
            hist = level_hist.setdefault(tuple(p.field), [])
            if dev is not None and len(hist) >= BIMODAL_MIN_HISTORY:
                med = float(np.median(hist))
                thr = max(BIMODAL_MIN_FRAC, BIMODAL_MAD_K * float(np.median(np.abs(np.array(hist) - med))))
                if abs(dev - med) > thr:
                    row = {"name": p.name, "field": list(p.field), "dev_pct": round(100 * dev, 3),
                           "level_median_pct": round(100 * med, 3), "threshold_pct": round(100 * thr, 3)}
                    if n_reread < reread_cap:
                        n_reread += 1
                        again = {st: read_one(p, st, 0.0) for st in order}
                        dev2 = _off_id_dev(again)
                        if dev2 is not None and abs(dev2 - med) <= thr:
                            kept, rule = again, "reread_consistent"          # the first pass was the outlier
                        elif dev2 is None:
                            kept, rule = got, "reread_unusable"
                        else:
                            kept, rule = {st: _median_read(p.name, [got[st], again[st]]) for st in states}, "median_of_both"
                        for st in states:
                            rereads[st].append({"name": p.name, "reads": [got[st].as_dict(), again[st].as_dict()], "kept": rule})
                        row.update({"reread": True, "dev2_pct": None if dev2 is None else round(100 * dev2, 3), "rule": rule})
                        got = kept
                        dev = _off_id_dev(got)
                    else:
                        row.update({"reread": False, "rule": "cap_reached"})
                    bimodal.append(row)
                    warnings.append({"kind": "off_read_bimodal", **row})
                    _anomaly(s.events, phase=phase, kind="off_read_bimodal", **row)
            if dev is not None:
                hist.append(dev)
        for st in states:
            rd = got[st]
            sr = by_state[st]
            sr[p.name] = rd
            label = p.name if st is None else f"{p.name} [{st}]"
            if rd.xyz is None:
                warnings.append({"kind": "no_read", "name": label, "error": rd.error})
                _anomaly(s.events, phase=phase, kind="no_read", name=label, error=rd.error)
            elif p.kind == "aux" and p.name.endswith("_end") and p.name[:-4] in sr and sr[p.name[:-4]].y:
                a, b = sr[p.name[:-4]].y, rd.y
                if a and b and a > 0.05 and abs(b / a - 1.0) > DRIFT_WARN_FRAC:     # floor-level references (black) are noise
                    warnings.append({"kind": "drift", "name": label, "ref": p.name[:-4], "state": st, "start": a, "end": b, "frac": b / a - 1.0})
                    _anomaly(s.events, phase=phase, kind="reference_drift", name=label, start=a, end=b)
            if extra_per_read:
                extra_per_read(p, rd)
        if i % 5 == 4 or i == n - 1:
            flush()
        frac = (i + 1) / n
        for f in CHECKIN_FRACTIONS:
            if frac >= f and f not in fired:
                fired.add(f)
                checkin(f"progress_{int(f * 100)}", i)
        if time.time() - last_ci >= CHECKIN_EVERY_S:
            checkin("timed", i)
    finish(complete=True)
    result.metrics["elapsed_s"] = round(time.time() - t0, 1)
    for st in states:
        result.add_artifact(paths[st])
    return by_state if len(states) > 1 else reads


# ----------------------------------------------------------------------------- preflight seams (panel class, cell pitch)
SEAM_PANEL_CLASS = "fald_profile:panel_class"
SEAM_CELL_PITCH = "fald_profile:cell_pitch"   # never raised since fractional zone pitch (2026-10-19); still accepted
SEAM_OPTIONS = ("abort", "proceed")
# a panel.tech naming local dimming (with no backlight_zones on record) still counts as a zone-dimmed panel
LOCAL_DIMMING_TECH_WORDS = ("mini", "fald", "local", "zone")


# an EDGE-LIT local-dimming LCD (LED strips along one or two edges: a few columns / rows of long stripe "zones") is no
# full-array panel: the flow's zone model (a 2-D LED lattice behind the zones) does not describe it
EDGE_LIT_MAX_LINES = 2           # rows <= 2 or cols <= 2
EDGE_LIT_MIN_ZONES = 32          # fewer zones in all
EDGE_LIT_MAX_ASPECT = 4.0        # a zone more than 4x longer than wide (px)


def edge_lit_concern(cols: Optional[int], rows: Optional[int], cell_w: Optional[float] = None,
                     cell_h: Optional[float] = None) -> Optional[str]:
    """Why the zone grid looks EDGE-LIT (a reason string) or None: ``rows`` or ``cols`` <= 2, fewer than 32 zones, or a
    zone more than 4x longer than wide (from the panel's resolution, when known). Mechanical tests on the spec-sheet grid;
    the decision is the LLM's (seam ``fald_profile:panel_class``)."""
    if not cols or not rows:
        return None
    why = []
    if rows <= EDGE_LIT_MAX_LINES or cols <= EDGE_LIT_MAX_LINES:
        why.append(f"{cols}x{rows} zones: {min(cols, rows)} line(s) of zones along one axis")
    if cols * rows < EDGE_LIT_MIN_ZONES:
        why.append(f"{cols * rows} zones in all (< {EDGE_LIT_MIN_ZONES})")
    if cell_w and cell_h and max(cell_w / cell_h, cell_h / cell_w) > EDGE_LIT_MAX_ASPECT:
        why.append(f"{cell_w:.0f}x{cell_h:.0f}-px zones (aspect {max(cell_w / cell_h, cell_h / cell_w):.1f} > {EDGE_LIT_MAX_ASPECT:g})")
    return "; ".join(why) or None


def panel_class_concern(tech: Optional[str], zones: Any, emission: Optional[str] = None, *,
                        grid: Optional[tuple[int, int]] = None,
                        cell_px: Optional[tuple[float, float]] = None) -> Optional[str]:
    """Why the FALD profiling flow should NOT run on this panel unasked, from the profile's ``panel`` record (mechanical
    string / number tests only — the decision is the LLM's): ``"oled"`` (~40 min of static windows, a placement aid held
    for minutes and full-white peak windows — burn-in / retention risk, and no backlight zones to model),
    ``"no_local_dimming"``, or ``None`` (a zone-dimmed panel — the PA32UCXR's "mini-LED IPS" with 2304 zones).

    A stated ``panel.emission`` (``emission``: ``oled`` / ``backlight_global`` / ``backlight_local``) IS the class:
    the owner's word outranks what the tech string seems to say (a "mini-LED" whose dimming is off and stated
    ``backlight_global`` has no zones to model; an oddly named panel stated ``backlight_local`` passes). Without one:
    ``panel.tech`` naming OLED, else no ``backlight_zones`` and a tech naming none of mini / FALD / local / zone.

    A panel with local dimming whose zone grid (``grid`` = the run's --zones, ``cell_px`` = its zone size when the
    resolution is known) looks edge-lit (:func:`edge_lit_concern`) is ``"edge_lit"`` — whatever the stated emission (an
    edge-lit LCD's dimming IS local, just not full-array; a tech string alone never makes the call)."""
    stated = str(emission or "").strip().lower().replace("-", "_")
    if stated == "oled":
        return "oled"
    if stated == "backlight_global":
        return "no_local_dimming"
    t = str(tech or "").lower()
    if stated != "backlight_local":
        if "oled" in t:
            return "oled"
        if not zones and not any(w in t for w in LOCAL_DIMMING_TECH_WORDS):
            return "no_local_dimming"
    if grid is not None and edge_lit_concern(grid[0], grid[1], *(cell_px or (None, None))):
        return "edge_lit"
    return None


def _target_panel(args) -> dict[str, Any]:
    """The run's display as the profile records it: ``{display, tech, backlight_zones, emission, source[, error]}``
    (``emission`` = the STATED ``panel.emission``, None when the profile does not state one). ``--simulate``
    without ``--profile`` is the synthetic rehearsal display (:meth:`Profile.synthetic` — the mini-LED the synthetic
    FALD panel models); a profile that cannot be read, or has no display on the monitor, leaves the class unknown."""
    from .. import calibration_profile as cp
    if args.simulate and not getattr(args, "profile", None):
        profile, source = cp.Profile.synthetic(monitor=args.monitor), "synthetic (--simulate)"
    else:
        try:
            profile, source = cp.load_profile(getattr(args, "profile", None)), "profile"
        except Exception as exc:  # noqa: BLE001 - an unreadable profile is evidence for the seam, not a crash
            return {"display": None, "tech": None, "backlight_zones": None, "emission": None, "source": "unavailable",
                    "error": f"{type(exc).__name__}: {exc}"}
    try:
        disp = profile.display_for(args.monitor)
    except KeyError as exc:
        return {"display": None, "tech": None, "backlight_zones": None, "emission": None, "source": source,
                "error": str(exc.args[0] if exc.args else exc)}
    return {"display": disp.name, "tech": disp.panel.tech, "backlight_zones": disp.panel.backlight_zones,
            "emission": disp.panel.emission, "source": source}


def _decide_args(args) -> tuple[dict[str, tuple[str, Optional[str]]], list[str]]:
    """``--decide KEY=CHOICE[=REASON]`` (repeatable, the calibrate CLI's vocabulary) → ``{key: (choice, reason)}`` + the
    malformed specs."""
    out: dict[str, tuple[str, Optional[str]]] = {}
    bad: list[str] = []
    for spec in getattr(args, "decide", None) or ():
        key, sep, rest = str(spec).partition("=")
        choice, _, reason = rest.partition("=")
        if not sep or not key.strip() or not choice.strip():
            bad.append(str(spec))
            continue
        out[key.strip()] = (choice.strip().lower(), reason.strip() or None)
    return out, bad


def _seam(args, st: dict[str, Any], result: StageResult, *, key: str, question: str, recommendation: str,
          evidence: dict[str, Any], digest: dict[str, Any]) -> Optional[str]:
    """One preflight seam (design law: a judgment, never a default). The decision comes from ``--decide KEY=CHOICE``
    on the re-run, or replays from the run record when it was recorded for the SAME ``evidence`` (a ``--keep-geometry``
    re-entry); either is recorded in ``st['fald']['decisions']``. Undecided → the phase is BLOCKED with the request
    (question, options, recommendation, digest) in ``raw['seam']`` / ``advice`` and None is returned. ``abort`` blocks
    too (nothing has been shown or changed yet); ``proceed`` returns "proceed"."""
    code = key.split(":", 1)[-1]
    evidence = json.loads(json.dumps(evidence, default=str))
    request = {"key": key, "question": question, "options": list(SEAM_OPTIONS), "recommendation": recommendation,
               "digest": {**digest, "evidence": evidence}}
    decided, _ = _decide_args(args)
    recorded = (st["fald"].get("decisions") or {}).get(key)
    choice = reason = by = None
    if key in decided:
        choice, reason = decided[key]
        by = "--decide"
        if choice not in SEAM_OPTIONS:
            result.note(f"--decide {key}={choice}: not one of {list(SEAM_OPTIONS)} — the seam stays open")
            choice = None
    elif recorded and recorded.get("evidence") == evidence and recorded.get("choice") in SEAM_OPTIONS:
        choice, reason, by = recorded["choice"], recorded.get("reason"), "run record (same evidence)"
    if choice is None:
        result.raw["seam"] = request
        result.block(code, question)
        result.advice = {"default_policy_verdict": f"judge_{code}", "seam": key, "options": list(SEAM_OPTIONS),
                         "recommendation": recommendation,
                         "reasons": [f"decide, then re-run this preflight with --decide {key}=<{'|'.join(SEAM_OPTIONS)}>[=REASON]"]}
        return None
    st["fald"].setdefault("decisions", {})[key] = {"choice": choice, "reason": reason, "evidence": evidence,
                                                   "by": by, "at": time.time()}
    result.raw.setdefault("seams", {})[key] = {**request, "decision": choice, "reason": reason, "by": by}
    why = f"{by}: {reason}" if reason else by
    if choice == "abort":
        result.block(f"{code}_aborted", f"aborted at {key} ({why}) — nothing was entered or shown")
        return None
    result.action(f"{key}: proceed ({why})")
    return choice


def _panel_class_gate(args, st: dict[str, Any], result: StageResult, *, grid: Optional[tuple[int, int]] = None,
                      cell_px: Optional[tuple[float, float]] = None) -> bool:
    """Seam ``fald_profile:panel_class`` BEFORE anything is entered or shown: an OLED, a panel without local dimming
    on record, an edge-lit zone grid (``grid`` / ``cell_px``: the run's --zones and zone size), or an unknown panel.
    True = carry on (a full-array zone-dimmed panel passes silently)."""
    panel = _target_panel(args)
    emission = panel.get("emission")
    concern = panel_class_concern(panel["tech"], panel["backlight_zones"], emission, grid=grid, cell_px=cell_px)
    if concern is None:
        return True
    edge_why = edge_lit_concern(grid[0], grid[1], *(cell_px or (None, None))) if (concern == "edge_lit" and grid) else None
    if panel.get("error"):
        concern = "unknown_panel"
    tech, zones = panel["tech"], panel["backlight_zones"]
    name = panel["display"] or f"monitor {args.monitor}"
    why = {"oled": ("an OLED: the flow holds ~40 min of static windows, a placement aid for minutes and full-white peak "
                    "windows on screen — a burn-in / image-retention risk — and a self-emissive panel has no backlight "
                    "zones for the model to describe"),
           "no_local_dimming": ("a panel with no local dimming on record: the flow models a zone backlight, so on a "
                                "panel without one its register / grid / drive phases (~40 min of static patterns) end "
                                "in 'no transition' / 'no rings' anomalies"),
           "unknown_panel": (f"a panel the profile does not describe ({panel.get('error')}): whether it is a zone-dimmed "
                             "LCD, an OLED (burn-in risk) or a panel without local dimming cannot be told"),
           "edge_lit": (f"probably an EDGE-LIT local-dimming LCD ({edge_why}): the flow models a full-array backlight (a 2-D "
                        "LED lattice behind the zones); an edge-lit panel's stripe zones are not described by it, so ~40 min "
                        "of patterns would end in a panel file that fits nothing")}[concern]
    fix = ("do not profile an OLED with this flow" if concern == "oled"
           else "check --zones against the spec sheet: a full-array panel's zone grid" if concern == "edge_lit"
           else "set panel.emission / panel.tech / panel.backlight_zones for this display in the profile")
    stated = f", panel.emission {emission!r}" if emission else ""
    question = (f"{name} (panel.tech {tech!r}, backlight_zones {zones!r}{stated}) is {why}. abort = stop now — nothing "
                f"has been entered or shown ({fix}); proceed = run the FALD profiling flow on it anyway.")
    # The stated class joins the evidence only when the profile states one: a decision recorded for a profile
    # without the field replays as before, and stating (or changing) the class re-opens the seam.
    evidence = {"monitor": args.monitor, "display": panel["display"], "tech": tech, "backlight_zones": zones}
    if emission:
        evidence["emission"] = emission
    if concern == "edge_lit":                        # the grid joins the evidence only for the grid's own concern
        evidence["zones_grid"] = list(grid)
        if cell_px:
            evidence["cell_px"] = [round(float(cell_px[0]), 2), round(float(cell_px[1]), 2)]
    return _seam(args, st, result, key=SEAM_PANEL_CLASS, question=question, recommendation="abort",
                 evidence=evidence,
                 digest={"concern": concern, "profile_source": panel["source"], "error": panel.get("error"),
                         "local_dimming_words": list(LOCAL_DIMMING_TECH_WORDS),
                         **({"edge_lit": edge_why, "edge_lit_rules": {"max_lines": EDGE_LIT_MAX_LINES, "min_zones": EDGE_LIT_MIN_ZONES,
                                                                      "max_aspect": EDGE_LIT_MAX_ASPECT}}
                            if concern == "edge_lit" else {})}) == "proceed"


def _cell_pitch_gate(args, st: dict[str, Any], result: StageResult, width: int, height: int, cols: int, rows: int) -> bool:
    """The exported lattice, decided BEFORE measuring with the export's own arithmetic (:func:`dlc.fald.export.lattice_fit`).
    Since fractional zone pitch (2026-10-19, docs/fald-fractional-pitch.md) the lattice IS the frame — whole-pixel cells or
    the extent of a rational pitch — so it always covers the frame with every zone boundary on the panel's own grid; what
    is left is a hard refusal (mechanical) of a lattice the C++ loader cannot hold: more than 512 zones per axis, a frame
    over 65535 px, fewer pixels than zones. The ``fald_profile:cell_pitch`` seam of the whole-pixel exporter (a rounded
    lattice: an uncovered strip + zone drift) can no longer arise; its key stays accepted by ``--decide``. A fractional
    pitch is recorded (metrics ``lattice``) and noted. True = carry on."""
    from ..fald.export import lattice_fit
    lat = lattice_fit(width, height, cols, rows)
    (pw, ph) = lat["pitch_px"]
    grid = f"{width}x{height} at {cols}x{rows} zones (pitch {pw:g} x {ph:g} px)"
    if lat["fits"]:
        if lat["fractional"]:
            result.metrics["lattice"] = lat
            (zw0, zw1), (zh0, zh1) = lat["zone_px"]
            result.note(f"{grid}: a fractional zone pitch (zones of {zw0}-{zw1} x {zh0}-{zh1} px) — the panel file carries the "
                        "lattice extent (word 31) and needs a DesktopLUT build from 2026-10-19 on; older builds refuse it")
        return True
    result.metrics["lattice"] = lat
    result.block("lattice_refused", f"{grid}: {lat['refused']} — DesktopLUT's loader REFUSES such a panel file, so a ~40-min "
                 "profiling run would end in a file that never loads. Check --zones against the panel's spec sheet and the "
                 "monitor's resolution")
    return False


# ----------------------------------------------------------------------------- phases
INHERIT_PX_MM_TOL = 0.02            # an inherited run's pixel pitch and this run's may differ by this much (rounding)


def load_inherit_source(root: Path) -> tuple[Optional[dict[str, Any]], Optional[str]]:
    """(source, refusal) for ``--inherit <run dir>``: that run's record (``dlc_state.json`` → ``fald``) must hold a
    registered sensor (``register`` done) and a fit (``fit`` done, its fit JSON readable). The source carries the
    geometry, the fit result, its mode / monitor / floor, the nominal meter and the grid phase's step offsets (evidence:
    the origin the inherited grid check saw; the model's origin stays 0,0)."""
    root = Path(root)
    sp = root / _common.DLC_STATE_FILE
    if not sp.is_file():
        return None, f"{root} has no {_common.DLC_STATE_FILE} (not a DLC run directory)"
    try:
        fald = (json.loads(sp.read_text(encoding="utf-8")) or {}).get("fald") or {}
    except (OSError, ValueError) as exc:
        return None, f"{sp} is unreadable: {type(exc).__name__}: {exc}"
    phases = fald.get("phases") or {}
    inherited_register = bool(fald.get("inherit"))           # a run that itself inherited never ran register
    need = ("fit",) if inherited_register else ("register", "fit")
    missing = [p for p in need if (phases.get(p) or {}).get("status") != "done"]
    if missing or not fald.get("geometry"):
        return None, f"{root} is not a completed profiling run (phases not done: {missing or ['preflight']})"
    fp = Path(fald.get("fit_path") or "")
    if not fp.is_file():
        fp = root / "fald" / "fald_fit_result.json"
    try:
        fit = json.loads(fp.read_text(encoding="utf-8"))
    except (OSError, ValueError) as exc:
        return None, f"the inherited run's fit result is unreadable ({fp}): {type(exc).__name__}: {exc}"
    grid = None
    gp = root / "fald" / "grid.json"
    if gp.is_file():
        try:
            from ..fald.profile import PanelGeometry, grid_step
            geo = dict(fald["geometry"])
            geo["meter"] = tuple(geo["meter"])
            geo["body_mm"] = tuple(geo.get("body_mm", (37.0, 65.0)))
            sg = PanelGeometry(**geo)
            gpats, greads = _patterns_from_file(gp), _reads_from_file(gp)
            a0 = sg.base_params().stat_area0_px2
            steps = {ax: grid_step(gpats, greads, ax, a0, sg.cell_h if ax == "x" else sg.cell_w) for ax in ("x", "y")}
            grid = {"origin_x_px": steps["x"].get("offset_px"), "origin_y_px": steps["y"].get("offset_px"),
                    "ok": bool(steps["x"].get("ok") and steps["y"].get("ok"))}
        except (OSError, ValueError, KeyError, TypeError) as exc:
            grid = {"error": f"{type(exc).__name__}: {exc}"}
    return {"root": str(root.resolve()), "geometry": fald["geometry"], "fit": fit, "fit_path": str(fp.resolve()),
            "mode": fald.get("mode"), "monitor": fald.get("monitor"), "floor_nits": fald.get("floor_nits"),
            "meter_nominal": fald.get("meter_nominal"), "grid": grid, "quick": bool(fit.get("quick")),
            "inherited_from": (fald.get("inherit") or {}).get("run")}, None


def phase_preflight(args, ctx: RunContext, st: dict[str, Any], result: StageResult) -> None:
    from ..fald.profile import PanelGeometry
    from ..dogegen_window import resolve_monitor_rect
    mode = _common.run_mode(args, ctx)
    # a geometry nothing has measured with yet (a preflight that blocked late, or whose anomalies said to fix --zones /
    # move the meter) may be re-derived; once a MEASURING phase is done the CLI must not overwrite it
    measured = sorted(k for k, v in (st["fald"].get("phases") or {}).items()
                      if k not in ("preflight", "aid") and (v or {}).get("status") == "done")
    if st["fald"].get("geometry") and measured and not getattr(args, "keep_geometry", False):
        result.block("geometry_exists", f"this run already measured with its recorded panel geometry (phases done: {measured}); "
                     "re-deriving it from the command line would drop what was measured (white, SDR gamma, sensor position) — "
                     "pass --keep-geometry to re-enter this run, or start a new run")
        return
    _, bad = _decide_args(args)
    if bad:
        result.block("decide_arg", f"--decide takes KEY=CHOICE[=REASON]; malformed: {bad}")
        return
    controller = _common.make_controller(args, ctx)
    alive, state, err = _common.ping_controller(controller)
    result.preconditions["pipe_alive"] = alive
    if not alive:
        result.block("pipe_dead", f"DesktopLUT pipe unreachable: {err}")
        return
    mons = (controller.query_monitors() or {}).get("monitors") or []
    mon = next((m for m in mons if m.get("index") == args.monitor), None)
    rect = resolve_monitor_rect(mons, args.monitor)
    if mon is None or rect is None:
        result.block("monitor_unknown", f"monitor {args.monitor} not in query_monitors ({[m.get('index') for m in mons]})")
        return
    width, height = int(rect[2]), int(rect[3])
    cs = str(mon.get("color_space") or "")
    result.preconditions["color_space"] = cs
    result.preconditions["hdr_active"] = bool(mon.get("hdr_active"))
    if mode == "HDR" and cs and cs != "HDR":
        result.block("mode_mismatch", f"run mode HDR but monitor {args.monitor} reports {cs}")
        return
    if mode == "SDR" and cs == "HDR":
        result.block("mode_mismatch", f"run mode SDR but monitor {args.monitor} is in HDR")
        return
    result.preconditions["color_mode_source"] = mon.get("color_mode_source")
    acm = acm_off_anomaly(mode, mon) if not args.simulate else None
    if acm:
        result.anomaly(*acm)
    # zones + physical size — or, re-entering an existing run (augment / re-verify), the MEASURED geometry as it is
    # (white, SDR gamma, bit depth, sensor position): re-deriving it from the CLI would drop the measurements
    inherit_dir = getattr(args, "inherit", None)
    src = None
    if inherit_dir and getattr(args, "keep_geometry", False):
        result.block("inherit_arg", "--inherit starts a NEW run; a --keep-geometry re-entry keeps the inheritance it recorded")
        return
    if inherit_dir:
        if args.meter:
            result.block("inherit_arg", "--inherit takes the sensor position the inherited run REGISTERED (the meter must not "
                         "have moved since); --meter contradicts it")
            return
        src, why = load_inherit_source(Path(inherit_dir))
        if src is None:
            result.block("inherit_source", why)
            return
    if getattr(args, "keep_geometry", False) and st["fald"].get("geometry"):
        g = _geometry(st)
        if (g.width, g.height) != (width, height):
            result.block("geometry_changed", f"the run was profiled at {g.width}x{g.height}; monitor {args.monitor} is now {width}x{height}")
            return
        cols, rows, px_mm, meter, bit_depth = g.cols, g.rows, g.px_mm, g.meter, g.bit_depth
        if str(g.transfer) != ("pq" if mode == "HDR" else "gamma"):
            result.block("mode_mismatch", f"the run was profiled with transfer {g.transfer}; this is {mode}")
            return
        result.action("kept the run's measured geometry (--keep-geometry)")
    else:
        # the zone grid is the spec sheet's: never a default (a silent 48x48 on any other panel profiled ~40 min of
        # patterns against the wrong lattice)
        if not getattr(args, "zones", None):
            result.block("zones_required", "give --zones COLSxROWS from the panel's spec sheet (the backlight zone grid, e.g. "
                         "48x48 for the PA32UCXR's 2304 zones); there is no default")
            return
        try:
            cols, rows = (int(v) for v in str(args.zones).lower().split("x"))
        except ValueError:
            result.block("zones_arg", "--zones must be COLSxROWS (e.g. 48x48 for the PA32UCXR's 2304 zones)")
            return
        if cols <= 0 or rows <= 0:
            result.block("zones_arg", f"--zones {args.zones}: both counts must be positive")
            return
        src_px = float((src or {}).get("geometry", {}).get("px_mm") or 0.0)
        if args.px_mm is not None:
            px_mm = float(args.px_mm)
        elif args.diagonal_in is not None:
            px_mm = float(args.diagonal_in) * 25.4 / math.hypot(width, height)
        elif src_px > 0:
            px_mm = src_px
        else:
            result.block("size_arg", "give --diagonal-in (panel diagonal, inches) or --px-mm")
            return
        if not math.isfinite(px_mm) or px_mm <= 0:
            result.block("size_arg", "panel size (--diagonal-in / --px-mm) must be positive")
            return
        if src_px > 0 and abs(px_mm / src_px - 1.0) > INHERIT_PX_MM_TOL:
            result.block("inherit_mismatch", f"pixel pitch {px_mm:.5f} mm differs from the inherited run's {src_px:.5f} mm by more "
                         f"than {100 * INHERIT_PX_MM_TOL:.0f} % — not the same panel (or a wrong --diagonal-in)")
            return
        if src is not None:
            meter = tuple(int(v) for v in src["geometry"]["meter"])
        else:
            meter = tuple(int(v) for v in str(args.meter or f"{width // 2 - 30},{height // 2 + 30}").split(","))
        bit_depth = int(args.bit_depth or (10 if mode == "HDR" else 8))
        g = PanelGeometry(width=width, height=height, cols=cols, rows=rows, px_mm=px_mm, meter=meter,
                          transfer="pq" if mode == "HDR" else "gamma", bit_depth=bit_depth,
                          white_nits=float(args.white_nits or (1000.0 if mode == "HDR" else 120.0)))
    # panel class (OLED / no local dimming / edge-lit zone grid / unknown panel) and the exported lattice: both before
    # anything is entered or shown (an inexact pitch used to be only a medium `cell_not_integer` anomaly — and the C++
    # loader refused an oversized lattice after the ~40-min run)
    # (the lattice first: a refusal is mechanical — no seam is opened on a grid the loader would refuse anyway)
    if not _cell_pitch_gate(args, st, result, g.width, g.height, g.cols, g.rows):
        return
    if not _panel_class_gate(args, st, result, grid=(g.cols, g.rows), cell_px=(g.width / g.cols, g.height / g.rows)):
        return
    from ..fald.profile import inherit_from_fit, plan_dropped, plan_summary
    inherit_rec = None
    if src is not None:
        inherit_rec, refusal = inherit_from_fit(src["fit"], src["geometry"], g)
        if inherit_rec is None:
            result.block("inherit_mismatch", f"cannot inherit {src['root']}: {refusal}")
            return
        inherit_rec.update({k: src.get(k) for k in ("root", "mode", "monitor", "fit_path", "floor_nits", "grid", "quick",
                                                   "inherited_from")})
        inherit_rec["run"] = inherit_rec.pop("root")
        inherit_rec["at"] = time.time()
    keep = bool(getattr(args, "keep_geometry", False))
    express = bool(getattr(args, "express", False)) or (keep and bool(st["fald"].get("express")))
    if not keep:
        st["fald"].pop("inherit", None)
        if inherit_rec is not None:
            st["fald"]["inherit"] = inherit_rec
            if src.get("meter_nominal"):
                st["fald"]["meter_nominal"] = list(src["meter_nominal"])
    st["fald"]["express"] = express
    inherited = bool(st["fald"].get("inherit"))
    st["fald"]["geometry"] = g.as_dict()
    st["fald"]["mode"] = mode
    st["fald"]["monitor"] = args.monitor
    result.metrics.update({"width": width, "height": height, "cols": cols, "rows": rows, "cell_px": [g.cell_w, g.cell_h],
                           "px_mm": round(px_mm, 5), "meter_nominal": list(meter), "bit_depth": bit_depth,
                           "min_gap_px": [g.min_gap_h, g.min_gap_v], "mode": mode, "express": express,
                           "plan": plan_summary(g, express=express, inherited=inherited)})
    if inherited:
        rec = st["fald"]["inherit"]
        result.metrics["inherit"] = {k: rec.get(k) for k in ("run", "mode", "meter", "stage_a", "grid")}
        result.action(f"inherited the panel geometry of {rec.get('run')} ({rec.get('mode')}): sensor {rec.get('meter')}, "
                      "K_true / aperture / tmin — this run skips register, grid and leak and drive's dark patterns")
        result.note("an inherited run reads at the inherited run's REGISTERED sensor position: the meter must not have moved "
                    "since that run (same spot, same contact); if it has, start a run without --inherit")
        if rec.get("monitor") is not None and rec.get("monitor") != args.monitor:
            result.note(f"the inherited run profiled monitor {rec.get('monitor')}; this run is monitor {args.monitor} (same "
                        "resolution and zone grid — check it is the same display)")
        if rec.get("quick") and not args.simulate:
            result.anomaly("inherit_quick_fit", f"the inherited fit ({rec.get('fit_path')}) is a --quick smoke fit: its K_true is "
                           "weakly converged", "medium")
    ident = getattr(args, "write_identity_panel", None)
    if ident:
        from ..fald.profile import export_identity_panel_file
        try:
            info = export_identity_panel_file(g, Path(ident))
        except (OSError, ValueError, RuntimeError) as exc:
            result.anomaly("identity_panel_failed", f"--write-identity-panel {ident}: {type(exc).__name__}: {exc}", "medium")
        else:
            result.add_artifact(Path(ident))
            result.metrics["identity_panel"] = {"path": str(Path(ident).resolve()), "format": info.get("format"),
                                                "bytes": info.get("bytes")}
            result.action(f"wrote an identity panel file (gain 1..1, tmin 0) to {ident}")
    dropped = plan_dropped(g, express=express)
    if dropped:
        result.anomaly("patterns_off_panel", f"the meter spot loses patterns to the panel edge: {dropped} — move the meter "
                       "toward the centre (one cell inside, not on a cell corner)", "medium")
    # hook / overlay path
    hook = (state or {}).get("hook") or {}
    result.preconditions["hook_active"] = bool(hook.get("active"))
    st["fald"]["render_path"] = "hook" if hook_renders(state) else "overlay"
    result.metrics["render_path"] = st["fald"]["render_path"]
    if st["fald"]["render_path"] == "hook" and not args.simulate:
        # (until 2026-12-15 a medium `hook_active` anomaly said the FALD layer ran only in the overlay path: stale since
        # the layer runs inside the DWM hook — augment / verify follow it there, OverlayTracker / wait_hook_fald)
        result.note("DesktopLUT renders through the DWM hook: the FALD layer (augment / verify) runs inside the hook; its "
                    "activation is read from state.get (hook.fald_panels, fald_refusal, fald_core_governor), not from the "
                    "overlay — profiling reads (layer off) are unaffected")
    # enter the native state: calibration.enter + identity MHC (the probe's FALD_NATIVE=1)
    # `entered` = this run holds an open calibration session (entered, not yet exited): phase_restore gates its
    # exit(restore_snapshot=True) on it, so a --no-native run (which never enters) is not reported as a lost stack.
    st["fald"].setdefault("entered", False)
    result.metrics["entered_calibration"] = bool(st["fald"]["entered"])
    if not args.no_native:
        dummy = default_dummy_icc(mode)
        # A profiling pass is ~40 minutes of phases — the flow most likely to be interrupted — and its whole restore is
        # the calibration snapshot (phase_restore): probe for an earlier session BEFORE entering, as enter-neutral does.
        stale = _common.stale_calibration_session(controller)
        result.metrics["stale_calibration_mode"] = stale is not None
        try:
            enter = controller.enter_neutral(args.monitor, mode, str(resolve_profile_path(dummy.path)), reason="DLC fald-profile")
        except Exception as exc:  # noqa: BLE001
            # A client-side failure (e.g. the pipe timeout, where the spec says the enter may still be
            # APPLIED server-side) cannot prove the server did NOT enter: unknown → restore attempts it.
            st["fald"]["entered"] = None
            # Persisted for phase_restore: on a pre-snapshot-store server a stale session on this monitor
            # means its one restore slot holds the CLEARED state — a "restored" answer must not read as complete.
            st["fald"]["stale_tell"] = _common.note_stale_calibration(result, stale, None, monitor=args.monitor, mode=mode)
            result.fail("enter_native_failed", f"{type(exc).__name__}: {exc}")
            return
        st["fald"]["entered"] = True
        result.metrics["entered_calibration"] = True
        result.action("entered calibration mode (layers cleared, dummy ICC associated)")
        result.raw["calibration_enter"] = enter
        # None = a server predating the snapshot store (it overwrites its restore slot on every enter)
        result.metrics["snapshot_retained"] = enter.get("snapshot_retained") if isinstance(enter, dict) else None
        tell = _common.note_stale_calibration(result, stale, enter, monitor=args.monitor, mode=mode)
        st["fald"]["stale_tell"] = tell
        if tell is not None:
            result.metrics["stale_session_mismatch"] = tell["mismatch"]
        try:
            native = None
            if mode == "HDR":
                try:
                    from ..calibrate import dip_record_for, dip_store_path
                    from ..dip import DipStore
                    from .. import calibration_profile as cp
                    profile = cp.load_profile(getattr(args, "profile", None))
                    rec = dip_record_for(DipStore.load(dip_store_path(profile, ctx.root)), profile.display_for(args.monitor).name, mode)
                    native = getattr(rec, "native_primaries", None) if rec else None
                except Exception:  # noqa: BLE001 - bootstrap primaries are fine for identity in HDR
                    native = None
            prim, src = neutral_audit.identity_primaries(mode, native)
            controller.set_primaries(args.monitor, mode, prim)
            controller.set_white(args.monitor, mode, *neutral_audit.D65_XY)
            controller.apply_mhc(args.monitor, mode)
            result.action(f"associated an identity MHC ({src} primaries, D65)")
            time.sleep(0.0 if args.simulate else 3.0)
        except Exception as exc:  # noqa: BLE001
            result.fail("enter_native_failed", f"{type(exc).__name__}: {exc}")
            return
    audit = neutral_audit.neutral_state_audit(controller, args.monitor, mode)
    result.raw["neutral_audit"] = audit
    violations = neutral_audit.neutral_violations(audit, require_profile=not args.no_native and not args.simulate,
                                                  require_session=not args.no_native)
    if violations:
        result.block("not_neutral", "; ".join(violations))
        return
    result.preconditions["layers_off"] = True
    result.metrics["overlay"] = audit.get("overlay")
    st["fald"]["phases"]["preflight"] = {"status": "done", "at": time.time()}
    plan = result.metrics["plan"]
    if inherited:
        result.advice = {"default_policy_verdict": "proceed_to_drive",
                         "reasons": ["pipe alive, geometry inherited, native state entered, no layer on — the LLM confirms "
                                     "the meter has not moved since the inherited run, then `drive` (register, grid and leak "
                                     f"are inherited); ≈ {plan['minutes_est']:.0f} min of reads"]}
    else:
        result.advice = {"default_policy_verdict": "proceed_to_register",
                         "reasons": ["pipe alive, geometry recorded, native state entered, no layer on — the LLM confirms the "
                                     "meter is placed at the nominal spot with the placement aid before `register`",
                                     f"≈ {plan['minutes_est']:.0f} min of reads ({plan['total_reads']})"
                                     + (" — express plans" if express else "")]}


def phase_aid(args, ctx: RunContext, st: dict[str, Any], result: StageResult) -> None:
    """Placement aid (no meter): the i1D3 BODY footprint as a dim mid-grey rectangle centred on the nominal
    sensor spot, on a dim field (60 on 8 nits — it can stay on screen for minutes; FALD probe hygiene:
    no full-signal static frames). Paints via the daemon and returns; run `register` once the meter sits on it."""
    g = _geometry(st)
    if args.simulate:
        result.note("simulated: nothing to paint")
        return
    from ..fald.shapes import ShapesPresenter
    host, _, srv_port = str(args.dogegen_server or "127.0.0.1:28930").partition(":")
    pres = ShapesPresenter(host or "127.0.0.1", int(srv_port or 28930), settle_seconds=0.0)
    if not pres.ping():
        result.block("daemon", f"dogegen daemon not reachable at {host}:{srv_port}")
        return
    bw, bh = g.body_px
    nominal = tuple(st["fald"].get("meter_nominal") or g.meter)
    pres.paint([_bg_code(g.grey(8.0)), (g.grey(60.0), g.rect(nominal[0] - bw / 2, nominal[1] - bh / 2, bw, bh))])
    pres.close()
    result.action(f"painted the body aid {bw:.0f}x{bh:.0f} px centred on {nominal} (60 nits on 8 nits)")
    result.metrics.update({"aid_centre_px": list(nominal), "body_px": [round(bw), round(bh)]})
    result.advice = {"default_policy_verdict": "place_meter_then_register",
                     "reasons": ["centre the meter body on the dim rectangle; register then finds the sensor to ~5 px"]}


def _bg_code(code3):
    return (tuple(code3), (0.0, 0.0, 1.0, 1.0))


def _express(st: dict[str, Any]) -> bool:
    return bool(st["fald"].get("express"))


def _inherited(st: dict[str, Any]) -> bool:
    return bool(st["fald"].get("inherit"))


def _plan(s: Session, name: str):
    """The phase's patterns for this run (express / inherited: :func:`dlc.fald.profile.make_plan`)."""
    from ..fald.profile import make_plan
    return make_plan(name, _geometry(s.st), express=_express(s.st), inherited=_inherited(s.st))


INHERIT_NEXT = {"register": "drive", "grid": "drive", "leak": "rings"}


def _inherited_skip(st: dict[str, Any], result: StageResult, phase: str) -> bool:
    """An inherited run does not run ``phase`` (register / grid / leak: the inherited run measured what they measure).
    True = skipped (recorded, a note, the advice names the next phase); nothing is shown, no meter is opened."""
    if not _inherited(st) or phase not in INHERIT_NEXT:
        return False
    nxt = INHERIT_NEXT[phase]
    rec = st["fald"]["inherit"]
    st["fald"]["phases"][phase] = {"status": "skipped", "at": time.time(), "inherited_from": rec.get("run")}
    result.note(f"{phase}: inherited from {rec.get('run')} — not measured in this run")
    result.metrics["inherited"] = True
    result.advice = {"default_policy_verdict": f"proceed_to_{nxt}", "reasons": [f"{phase} is inherited (--inherit)"]}
    return True


def _transport_check(s: Session, result: StageResult, g) -> bool:
    """The daemon must draw the THIRD rectangle (stdin transport): False = blocked ``transport``."""
    from ..fald.shapes import transport_check_frame
    mid = g.code(0.3 * g.white_nits)
    frame = transport_check_frame(g.width, g.height, g.meter, g.max_code, mid)
    xyz, _, err = s.read("REG:transport", frame, (mid, mid, mid))
    if xyz is None:
        xyz, _, err = s.read("REG:transport", frame, (mid, mid, mid))      # one retry (a first read after a mode switch can time out)
    expect = 0.3 * g.white_nits
    # a first-rectangle-only transport leaves the meter on black (≈ 0); the window itself may read well under its
    # request on a mini-LED (HDR: a 600-px window on black reads ~40 % — the small-highlight crush), so 10 % is the bar
    ok = xyz is not None and xyz[1] > 0.10 * expect
    result.preconditions["transport_ok"] = ok
    result.raw["transport"] = {"read_nits": xyz[1] if xyz else None, "expect_nits": expect, "error": err}
    if not ok:
        result.block("transport", f"multi-rectangle frame not drawn (read {xyz[1] if xyz else None} nits, expected ≈ {expect:.0f}): "
                     "restart the dogegen daemon with --stdin")
        return False
    return True


def phase_register(s: Session, result: StageResult) -> None:
    from ..fald.profile import register_sensor, register_sweep
    if _inherited_skip(s.st, result, "register"):
        return
    g = _geometry(s.st)
    # 1) transport
    if not _transport_check(s, result, g):
        return
    # 2) registration: a bright window's edge stepped across the nominal sensor (kernel-free)
    pats = _plan(s, "register")
    reads = _run_patterns(s, "register", pats, result)
    if result.status != "ran":
        return
    floor = reads["REG:black"].y or 0.0
    reg = register_sensor(g, pats, reads)
    if not reg["ok"]:
        result.fail("registration", f"sensor not found: x {reg['x']}, y {reg['y']} — is the meter on the panel at the nominal spot?")
        return
    sensor = [int(v) for v in reg["sensor_px"]]
    shift = math.hypot(sensor[0] - g.meter[0], sensor[1] - g.meter[1])
    # register.json's meter stamp is the PRE-registration position its patterns were drawn at; add what it found
    rp = _phase_file(s.ctx, "register")
    try:
        raw = json.loads(rp.read_text(encoding="utf-8"))
        raw["sensor_px"] = sensor
        atomic_write_text(rp, json.dumps(raw, indent=1))
    except (OSError, ValueError) as exc:
        result.note(f"could not add sensor_px to {rp.name}: {exc}")
    # phase files from a build before the meter stamp were read at the CURRENT meter: remember it before it moves
    unstamped = _unstamped_phase_files(s.ctx)
    if unstamped:
        cur = [int(v) for v in g.meter]
        legacy = s.st["fald"].get("legacy_meter")
        if not legacy:
            s.st["fald"]["legacy_meter"] = cur
            s.st["fald"]["legacy_meter_files"] = unstamped
            result.action(f"recorded legacy_meter {cur} for the unstamped phase files {unstamped} before re-registering")
        elif [int(v) for v in legacy] != cur and not set(unstamped) <= set(s.st["fald"].get("legacy_meter_files") or ()):
            # (files already on the recorded list were read at legacy_meter by construction: a later re-registration
            # moving the meter again is not ambiguous for them; a hand-set legacy_meter has no list)
            result.anomaly("legacy_meter_ambiguous", f"unstamped phase files {unstamped} exist, the run's legacy_meter is {list(legacy)} "
                           f"(kept, never overwritten) but the meter before this registration was {cur} — which position those "
                           f"files were read at is ambiguous (recorded list: {s.st['fald'].get('legacy_meter_files')}); the fit "
                           "builds them at legacy_meter", "medium")
    s.st["fald"]["geometry"]["meter"] = sensor
    s.st["fald"]["meter_nominal"] = list(g.meter)
    s.st["fald"]["floor_nits"] = floor
    result.metrics.update({"sensor_px": sensor, "nominal_px": list(g.meter), "shift_px": round(shift, 1), "floor_nits": floor,
                           "x": reg["x"], "y": reg["y"],
                           "aperture_est_px": [reg["x"].get("width_10_90_px"), reg["y"].get("width_10_90_px")]})
    span = register_sweep(g, _express(s.st))[0]
    if shift > span - 0.3 * span:
        result.anomaly("placement_off", f"sensor registered {shift:.0f} px from the nominal spot (near the sweep's edge) — "
                       "re-check the placement aid or pass --meter with the registered spot and re-run", "medium")
    s.st["fald"]["phases"]["register"] = {"status": "done", "at": time.time()}
    result.advice = {"default_policy_verdict": "proceed_to_grid",
                     "reasons": [f"sensor at {sensor} ({shift:.0f} px from nominal); patterns from here on use it"]}


def phase_grid(s: Session, result: StageResult) -> None:
    from ..fald.profile import grid_step
    if _inherited_skip(s.st, result, "grid"):
        return
    g = _geometry(s.st)
    pats = _plan(s, "grid")
    reads = _run_patterns(s, "grid", pats, result)
    if result.status != "ran":
        return
    a0 = g.base_params().stat_area0_px2
    steps = {"x": grid_step(pats, reads, "x", a0, g.cell_h), "y": grid_step(pats, reads, "y", a0, g.cell_w)}
    result.metrics["steps"] = steps
    for ax, stp in steps.items():
        if not stp.get("ok") or stp["contrast"] < 0.01:
            result.anomaly(f"grid_step_weak_{ax}", f"{ax}: no transition across the spec boundary (plateau contrast "
                           f"{100 * stp.get('contrast', 0):.1f} %) — the zone grid may not match --zones, or local dimming "
                           "is off in this mode", "high")
        elif abs(stp.get("offset_px", 0)) > 25:
            result.anomaly(f"grid_offset_{ax}", f"{ax}: the transition sits {stp['offset_px']:+.0f} px from where the spec grid "
                           "puts it (± ~10 px from the A0 prior) — an origin offset the model does not carry (it assumes "
                           "origin 0,0), or the zone count is wrong", "medium")
    s.st["fald"]["phases"]["grid"] = {"status": "done", "at": time.time()}
    result.advice = {"default_policy_verdict": "proceed_to_drive" if not result.anomalies else "judge_grid",
                     "reasons": [f"x step {steps['x'].get('offset_px')} px, y step {steps['y'].get('offset_px')} px from the spec boundaries"]}


def phase_drive(s: Session, result: StageResult) -> None:
    from ..fald.profile import chan_weights_from_reads, drive_curve_from_reads, fit_sdr_gamma, flat_sweep
    g = _geometry(s.st)
    inherited = _inherited(s.st)
    if inherited and not (s.st["fald"].get("phases") or {}).get("register", {}).get("status") == "done":
        # register's transport check did not run in this run: the multi-rectangle frames start here
        if not _transport_check(s, result, g):
            return
    pats = _plan(s, "drive")
    reads = _run_patterns(s, "drive", pats, result)
    if result.status != "ran":
        return
    white = reads["DRV:white"].y
    if not white or white <= 0:
        result.fail("white_unreadable", "the full-field white did not read")
        return
    if s.st["fald"].get("floor_nits") is None and reads.get("DRV:black") is not None and reads["DRV:black"].y is not None:
        # no registration in this run (inherited): the full-field black is the meter floor
        s.st["fald"]["floor_nits"] = float(reads["DRV:black"].y)
        result.metrics["floor_nits"] = s.st["fald"]["floor_nits"]
    floor = float(s.st["fald"].get("floor_nits") or 0.0)
    cw = chan_weights_from_reads(reads)
    sweep = flat_sweep(g, pats, reads)
    gamma = fit_sdr_gamma(sweep, white, g.max_code) if g.transfer == "gamma" else None
    geo = s.st["fald"]["geometry"]
    geo["white_nits"] = white
    if gamma:
        geo["sdr_gamma"] = gamma
    g2 = _geometry(s.st)
    dc = drive_curve_from_reads(g2, pats, reads, floor_nits=max(floor, 0.004))   # nits from the window CODES under the measured white
    s.st["fald"]["drive_curve"] = dc
    s.st["fald"]["chan_weights"] = list(cw) if cw else None
    result.metrics.update({"white_nits": white, "chan_weights": cw, "sdr_gamma": gamma, "flat_sweep": sweep,
                           "drive_curve": dc, "drive_curve_usable": bool(dc),
                           "peak_windows": {p.meta["size_px"]: reads[p.name].y for p in pats if p.group == "peak" and p.name in reads},
                           "hole": {p.meta["size_px"]: reads[p.name].y for p in pats if p.group == "hole" and "size_px" in p.meta and p.name in reads}})
    if not dc:
        result.note("the code-0 drive sweep is at the meter floor: the drive curve will be fitted as a power law from the "
                    "grey-field rings@drive patterns (Stage B)")
    eotf_dev = [abs(r["measured_nits"] / r["expected_nits"] - 1.0) for r in sweep if r["expected_nits"] > 5 * max(floor, 0.004)]
    if eotf_dev and max(eotf_dev) > 0.15:
        result.anomaly("eotf_off", f"flat fields deviate up to {100 * max(eotf_dev):.0f} % from the coded transfer — "
                       "check the daemon's mode/bit depth and that the panel is in its native state", "medium")
    s.st["fald"]["phases"]["drive"] = {"status": "done", "at": time.time()}
    result.advice = {"default_policy_verdict": "proceed_to_rings" if inherited else "proceed_to_leak",
                     "reasons": [f"white {white:.1f} nits, R/G/B shares {cw}, " + (f"SDR gamma {gamma:.3f}" if gamma else "PQ")]}


def _simple_measure_phase(s: Session, result: StageResult, phase: str) -> Optional[dict]:
    pats = _plan(s, phase)
    reads = _run_patterns(s, phase, pats, result)
    if result.status != "ran":
        return None
    s.st["fald"]["phases"][phase] = {"status": "done", "at": time.time()}
    return {"patterns": pats, "reads": reads}


def phase_leak(s: Session, result: StageResult) -> None:
    if _inherited_skip(s.st, result, "leak"):
        return
    out = _simple_measure_phase(s, result, "leak")
    if not out:
        return
    floor = float(s.st["fald"].get("floor_nits") or 0.004)
    above = [p.name for p in out["patterns"] if p.kind == "abs" and out["reads"][p.name].y and out["reads"][p.name].y > FLOOR_SNR * max(floor, 0.004)]
    result.metrics["leak_above_floor"] = len(above)
    result.metrics["leak_total"] = sum(1 for p in out["patterns"] if p.kind == "abs")
    if len(above) < 6:
        result.anomaly("leak_at_floor", f"only {len(above)} code-0 leak reads are above 3× the meter floor — K_true will be weakly "
                       "constrained (expected on an SDR-white panel; the rings still carry the compensation error)", "medium")
    result.advice = {"default_policy_verdict": "proceed_to_rings", "reasons": [f"{len(above)} usable code-0 leak reads"]}


def phase_rings(s: Session, result: StageResult) -> None:
    from ..fald.profile import RING_MAIN_NITS, ref_means
    out = _simple_measure_phase(s, result, "rings")
    if not out:
        return
    refs = ref_means(out["patterns"], out["reads"])
    ratios = {p.name: out["reads"][p.name].y / refs[p.ref] for p in out["patterns"]
              if p.kind == "ratio" and p.name in out["reads"] and out["reads"][p.name].y is not None and refs.get(p.ref)}
    main = [v for k, v in ratios.items() if k.startswith(f"RING{RING_MAIN_NITS:g}:") and "fine" not in k and "area" not in k and "drive" not in k]
    amp = (max(main) - min(main)) if main else 0.0
    result.metrics.update({"n_ratios": len(ratios), "ring_min": min(main) if main else None, "ring_max": max(main) if main else None,
                           "ring_amplitude": amp})
    if amp < 0.02:
        result.anomaly("no_rings", f"grey rings span only {100 * amp:.1f} % — this panel/mode shows no compensation error at the "
                       "meter; a FALD layer would have nothing to correct (local dimming off, or a firmware without "
                       "spatial compensation)", "high")
    result.advice = {"default_policy_verdict": "proceed_to_fit" if amp >= 0.02 else "judge_no_rings",
                     "reasons": [f"ring ratios {min(main):.3f}…{max(main):.3f} at 10 nits" if main else "no ring ratios"]}


def _collect_items(s: Session):
    """Fit items from every measured phase file, each built at the sensor position ITS reads were taken at (a file
    stamps ``meter``; files from before the stamp use ``legacy_meter``; with neither, the geometry's sensor and a
    ``meter_unstamped`` anomaly). ``--augment-regime id`` takes the augment patterns read through the awake overlay in
    identity instead of with the layer off; ``auto`` (default) = id when the run's CURRENT augment read identity
    (``phases.augment.states``) and augment_id.json is complete, else off. The regime actually used replaces
    ``args.augment_regime`` (and is recorded in the run as ``augment_regime``). With both augment state files present,
    their reference-twin outliers (``ref_outlier``) go to the phase metrics — evidence only, the items are unchanged."""
    from ..fald.profile import build_items, choose_scale, ref_means, weight_items
    g = _geometry(s.st)
    _, cw, ch = choose_scale(g.width, g.height, g.cols, g.rows)
    legacy = s.st["fald"].get("legacy_meter")
    requested = getattr(s.args, "augment_regime", "auto") or "auto"
    regime = requested
    fid = _phase_file(s.ctx, "augment_id")
    if requested == "auto":
        current_id = "id" in ((s.st["fald"].get("phases") or {}).get("augment") or {}).get("states", [])
        try:
            complete = fid.exists() and bool(json.loads(fid.read_text(encoding="utf-8")).get("complete"))
        except (OSError, ValueError):
            complete = False
        regime = "id" if (current_id and complete) else "off"
        if regime == "off" and fid.exists():
            why = "is INCOMPLETE (cancelled / crashed)" if current_id else "is not from the run's current augment (it read layer-OFF only)"
            _pending_anomaly(s.st, "augment_regime_fallback", f"augment_id.json {why}: --augment-regime auto uses the layer-OFF "
                             "augment reads; re-run augment with the panel file for identity data", "medium")
    elif requested == "id" and not fid.exists():
        _pending_anomaly(s.st, "augment_regime_unavailable", "--augment-regime id but the run has no augment_id.json (augment read "
                         "layer-OFF only, or not at all): the fit runs WITHOUT augment patterns", "medium")
    s.args.augment_regime = regime
    s.st["fald"]["augment_regime"] = {"requested": requested, "used": regime}
    pats, reads, items = [], {}, []
    incomplete, meters = [], {}
    floor = float(s.st["fald"].get("floor_nits") or 0.004)
    for phase in ("drive", "leak", "rings", "augment", "heldout"):
        f = _phase_file(s.ctx, "augment_id" if (phase == "augment" and regime == "id") else phase)
        if not f.exists():
            continue
        raw = json.loads(f.read_text(encoding="utf-8"))
        if not raw.get("complete", True):
            incomplete.append(f.stem)
        if raw.get("meter"):
            m = tuple(raw["meter"])
        elif legacy:
            m = tuple(legacy)
        else:
            m = tuple(g.meter)
            _pending_anomaly(s.st, "meter_unstamped", f"{f.name} carries no meter stamp and the run has no legacy_meter: its items are "
                             f"built at the geometry's sensor {list(m)} — wrong by the shift if that file was read before a later "
                             "re-registration (set fald.legacy_meter in dlc_state.json to the position it was read at)", "medium")
        meters[f.stem] = list(m)
        fp, fr = _patterns_from_file(f), _reads_from_file(f)
        pats += fp; reads.update(fr)
        items += build_items(fp, fr, (m[0] * cw / g.width, m[1] * ch / g.height), floor_nits=FLOOR_SNR * max(floor, 0.004), weight=False)
    s.st["fald"]["_incomplete_phases"] = incomplete
    s.st["fald"]["_item_meters"] = meters
    # evidence only: build_items resolves a reference twin within ITS file (the mean); with both augment state files
    # present, say which references the other state would have resolved differently
    foff, fid_ = _phase_file(s.ctx, "augment"), _phase_file(s.ctx, "augment_id")
    if foff.exists() and fid_.exists():
        try:
            ap, r_off, r_id = _patterns_from_file(foff), _reads_from_file(foff), _reads_from_file(fid_)
            outl = {}
            for name, rd, oth in (("augment", r_off, r_id), ("augment_id", r_id, r_off)):
                lst: list = []
                ref_means(ap, rd, other=oth, outliers=lst)
                if lst:
                    outl[name] = lst
            if outl:
                _pending_metric(s.st, "ref_outlier", outl)
        except (OSError, ValueError, KeyError) as exc:
            _pending_metric(s.st, "ref_outlier", {"error": f"{type(exc).__name__}: {exc}"})
    return g, pats, reads, weight_items(items)


def resolve_k0(k0_arg: Optional[float], *, drive_curve_usable: bool) -> tuple[float, Optional[str], Optional[str]]:
    """(k0, block detail, note) for ``--k0``: with a usable measured drive curve no power law is fitted, so any --k0 is
    ignored (a note, never a block); otherwise it must lie inside the drive exponent's fit bounds (0.2, 1.5)."""
    from ..fald.profile import DRIVE_K0
    if drive_curve_usable:
        note = (f"--k0 {float(k0_arg):g} ignored: the absolute drive sweep gave a usable drive curve (no power-law fit)"
                if k0_arg is not None else None)
        return DRIVE_K0, None, note
    k0 = DRIVE_K0 if k0_arg is None else float(k0_arg)
    if not (0.2 < k0 < 1.5):
        return k0, f"--k0 {k0:g} is outside the drive exponent's fit bounds (0.2, 1.5)", None
    return k0, None, None


def fit_anomalies(res: dict[str, Any], *, quick: bool = False) -> list[tuple[str, str, str]]:
    """(code, detail, severity) the fit raises for the LLM from :func:`dlc.fald.profile.run_fit`'s output: the tmin <-> k
    loop did not converge; Stage A underdetermined (no dark absolute read, or too few items for its fitted params); tmin
    unstable (a round moved it by more than a factor 1.5, or it sits within 10 % of a bound); a least-squares run that
    did not converge (``fit_not_converged``; under ``quick`` the small budget — the caller notes it instead) or is
    ill-conditioned (``fit_ill_conditioned``) from ``fit_warnings``."""
    out = []
    for w in res.get("fit_warnings") or []:
        if w.get("kind") == "not_converged" and not quick:
            out.append(("fit_not_converged", w["detail"], "medium"))
        elif w.get("kind") == "ill_conditioned":
            out.append(("fit_ill_conditioned", w["detail"] + " (the held-out report is the evidence that matters)", "medium"))
    cons = res.get("drive_k_consistency") or {}
    if cons and not cons.get("converged"):
        out.append(("drive_k_not_converged", f"Stage A's tmin and Stage B's drive exponent did not agree: {cons.get('reason')} "
                    f"(k {cons.get('k_start')} -> {cons.get('k_final')}, tmin {cons.get('tmin_rounds')}) — refit with --k0 0.40 / "
                    "0.70 (multi-start) and compare", "medium"))
    checks = res.get("stage_a_checks") or {}
    if checks.get("underdetermined"):
        out.append(("stage_a_underdetermined", "Stage A cannot pin its parameters from these absolute reads: "
                    + "; ".join(checks.get("reasons") or []) + f" — tmin {(res.get('stage_a') or {}).get('tmin')} is weakly "
                    "constrained (compare --k0 multi-starts; the rings / held-out report is the evidence that matters)", "medium"))
    unstable = list(cons.get("tmin_unstable_reasons") or [])
    if checks.get("tmin_bound") and not any(checks["tmin_bound"] in u for u in unstable):
        unstable.append(f"final: {checks['tmin_bound']}")
    if unstable:
        move = cons.get("last_tmin_move")
        out.append(("tmin_unstable", "tmin is not stable across the drive-exponent rounds / sits at its bound: " + "; ".join(unstable)
                    + f" (tmin rounds {cons.get('tmin_rounds')}" + (f", last round {100 * move:+.0f} %" if move is not None else "")
                    + ")", "medium"))
    return out


def phase_fit(s: Session, result: StageResult) -> None:
    from ..fald.profile import fade_report, params_from_dict, run_fit
    g, pats, reads, items = _collect_items(s)
    if not any(i["group"] == "rings" for i in items):
        result.block("no_rings_data", "run the rings phase first")
        return
    result.metrics["item_meters"] = s.st["fald"].pop("_item_meters", {})
    result.metrics["augment_regime"] = getattr(s.args, "augment_regime", "off")
    for ph in s.st["fald"].pop("_incomplete_phases", []):
        result.anomaly("partial_data", f"phase file {ph}.json is INCOMPLETE (cancelled or crashed mid-phase) — the fit uses "
                       "what is there; re-run that phase for a shippable fit", "medium")
    dc = s.st["fald"].get("drive_curve") or None
    cw = s.st["fald"].get("chan_weights")
    k0, k0_block, k0_note = resolve_k0(getattr(s.args, "k0", None), drive_curve_usable=bool(dc))
    if k0_note:
        result.note(k0_note)
    if k0_block:
        result.block("k0_arg", k0_block)
        return
    # black-frame LED boost (work guide P9, FaldParams.boost_lut): --boost-table, remembered by the run. Without one the
    # fit treats black-background reads (leaks, slivers, peak windows) and grey-field rings as ONE regime.
    boost_table = getattr(s.args, "boost_table", None) or s.st["fald"].get("boost_table")
    boost_kw: dict[str, Any] = {}
    if boost_table and str(boost_table).lower() != "none":
        from ..fald.boost import load_boost_table
        try:
            boost_kw = load_boost_table(boost_table, mode=str(s.st["fald"].get("mode") or s.args.mode), zones_total=g.cols * g.rows)
        except (OSError, ValueError) as exc:
            result.block("boost_table", str(exc))
            return
        s.st["fald"]["boost_table"] = str(Path(boost_table).resolve())
        result.action(f"black-frame LED boost: {len(boost_kw['boost_lut'])} steps (zone rule {boost_kw.get('boost_rule', 'dim')}) from {boost_table}")
    elif boost_table:
        s.st["fald"].pop("boost_table", None)
    result.metrics["boost_table"] = s.st["fald"].get("boost_table")
    base = g.base_params(**({"drive_curve": [tuple(x) for x in dc]} if dc else {}), **({"chan_weights": tuple(cw)} if cw else {}),
                         **boost_kw)
    quick = bool(s.args.quick)
    log = (lambda *a: print(*a, file=sys.stderr, flush=True)) if s.args.verbose else (lambda *a: None)
    t0 = time.time()
    inherit = s.st["fald"].get("inherit") or {}
    fixed = dict(inherit.get("stage_a") or {}) or None
    if fixed:
        result.action(f"Stage A inherited from {inherit.get('run')}: " + ", ".join(f"{k} {v:.4g}" for k, v in fixed.items()))
    knot_smooth = getattr(s.args, "knot_smooth", "off") or "off"
    res = run_fit(base, items, quick=quick, knots=s.args.knots, fit_drive_k=not dc, k0=k0, log=log, knot_smooth=knot_smooth,
                  fixed_stage_a=fixed)
    # evidence for the export seam: what each candidate pixel-luminance fade does to the measured rings (~45 s per fade
    # on ~100 items at 4K; dim items only — brighter items reuse the no-fade correction). With a knots estimate fitted,
    # BOTH estimates get a report (export --estimate may override the gate); fade_report = the fit's own choice.
    fr = fr_exp = fr_knots = None
    if getattr(s.args, "fade_report", True):
        fr_exp = fade_report(params_from_dict(res["params_exp"]), items, log=log)
        if res.get("params_knots"):
            fr_knots = fade_report(params_from_dict(res["params_knots"]), items, log=log)
        fr = fr_knots if res.get("estimate") == "knots" and fr_knots is not None else fr_exp
    strip = lambda rep: {k: {kk: vv for kk, vv in v.items() if kk != "rows"} for k, v in (rep or {}).items()}
    fit_path = _out_dir(s.ctx) / "fald_fit_result.json"
    payload = {"stage_a": res["stage_a"], "stage_b": res["stage_b"], "knots": res["knots"], "params": res["params"],
               "estimate": res.get("estimate"), "params_exp": res.get("params_exp"), "params_knots": res.get("params_knots"),
               "drive_curve_source": "measured" if dc else "power_law_fit", "k0": None if dc else k0,
               "boost_table": s.st["fald"].get("boost_table"),
               "drive_k_consistency": res.get("drive_k_consistency"), "stage_a_checks": res.get("stage_a_checks"),
               "stage_a_groups": res.get("stage_a_groups"), "stage_a_inherited": res.get("stage_a_inherited"),
               "stage_a_excluded": strip(res.get("stage_a_excluded")), "fit_warnings": res.get("fit_warnings"),
               "inherit": ({k: inherit.get(k) for k in ("run", "mode", "fit_path", "meter")} if inherit else None),
               "knot_smooth": knot_smooth, "area0_source": res.get("area0_source"),
               "area0_stage_a": res.get("area0_stage_a"), "area0_stage_b": res.get("area0_stage_b"),
               "abs_report_exported": res.get("abs_report_exported"),
               "stage_a_report": strip(res.get("stage_a_report")), "stage_a_report_at_k0": strip(res.get("stage_a_report_at_k0")),
               "drive_floor": res.get("drive_floor"), "by_level": res.get("by_level"), "fade_report": fr,
               "fade_report_exp": fr_exp, "fade_report_knots": fr_knots,
               "augment_regime": getattr(s.args, "augment_regime", "off"),
               "heldout": strip(res["heldout"]),
               "geometry": s.st["fald"]["geometry"], "mode": s.st["fald"].get("mode"), "n_items": res["n_items"],
               "elapsed_s": res["elapsed_s"], "quick": quick}
    atomic_write_text(fit_path, json.dumps(payload, indent=1, default=float))
    result.add_artifact(fit_path)
    summary = {k: {kk: round(vv, 3) if isinstance(vv, float) else vv for kk, vv in v.items() if kk != "rows"} for k, v in res["heldout"].items()}
    knots_m = {k: v for k, v in (res["knots"] or {}).items() if k not in ("heldout", "gate")}
    if res["knots"]:
        gate = res["knots"]["gate"]
        knots_m["gate"] = {k: v for k, v in gate.items() if k not in ("groups", "rules")}
        knots_m["gate"]["groups"] = {gname: {kk: (round(vv, 3) if isinstance(vv, float) else vv) for kk, vv in row.items()}
                                     for gname, row in gate["groups"].items()}
    result.metrics.update({"stage_a": res["stage_a"], "stage_b": res["stage_b"], "knots": knots_m, "estimate": res.get("estimate"),
                           "heldout": summary, "in_sample": strip({**res.get("stage_a_report", {}), **res.get("stage_b_report", {})}),
                           "n_items": res["n_items"], "area0_source": res.get("area0_source"),
                           "area0_stage_a": res.get("area0_stage_a"), "area0_stage_b": res.get("area0_stage_b"),
                           "abs_misses_exported": strip(res.get("abs_report_exported")),
                           "drive_k_consistency": res.get("drive_k_consistency"), "stage_a_checks": res.get("stage_a_checks"),
                           "drive_floor": res.get("drive_floor"), "by_level": res.get("by_level"),
                           "stage_a_excluded": strip(res.get("stage_a_excluded")), "fit_warnings": res.get("fit_warnings"),
                           "stage_a_inherited": res.get("stage_a_inherited"),
                           "diagnostics": {k: (res.get(k) or {}).get("diagnostics") for k in ("stage_a", "stage_b")},
                           "fade_report": {k: v for k, v in fr.items() if k != "items"} if fr else None,
                           "fade_report_other": ({k: v for k, v in (fr_exp if fr is fr_knots else fr_knots).items() if k != "items"}
                                                 if (fr is not None and fr_knots is not None) else None),
                           "elapsed_s": round(time.time() - t0, 1)})
    for code, detail, severity in fit_anomalies(res, quick=quick):
        result.anomaly(code, detail, severity)
    for w in res.get("fit_warnings") or []:
        if w.get("kind") == "not_converged" and w.get("quick"):
            result.note(w["detail"])                         # the --quick budget: expected, said, not an anomaly
    if res.get("stage_a_group_rule") == "boost_groups_kept":
        result.note("Stage A fitted the hole / peak reads although no boost table is set: without them the other absolute "
                    "reads cannot pin it (at the meter floor) — K_true / tmin may carry the panel's black-frame boost "
                    "(--boost-table fits it)")
    sa = res.get("stage_a") or {}
    if sa.get("frozen_reason"):
        result.note(f"Stage A: {sa['frozen_reason']}")
    fl = res.get("drive_floor")
    if fl and not fl.get("identified"):
        result.note(f"drive floor {fl['chosen_nits']:g} nits NOT identified by the data (candidates below the dimmest field "
                    f"{fl['dimmest_field_nits']:.3g} nits are indistinguishable) — a prior, not a measurement")
    if res.get("area0_source") == "rings@area" and res.get("area0_stage_a") and res.get("area0_stage_b"):
        result.note(f"A0: Stage A (absolute reads) {res['area0_stage_a']:.0f} px², exported (rings@area, Stage B) "
                    f"{res['area0_stage_b']:.0f} px² — see abs_misses_exported for what the exported model misses")
    s.st["fald"]["fit_path"] = str(fit_path)
    s.st["fald"]["phases"]["fit"] = {"status": "done", "at": time.time()}
    worst = max((v["mean_abs"] for v in res["heldout"].values() if v.get("mean_abs") is not None), default=None)
    reasons = [f"held-out worst group mean |err| {worst:.2f} (pp / %)" if worst is not None else "no held-out groups yet",
               "ProArt reference: rings ≈ 1.0–1.3 pp, comp ≈ 2 pp, orange ≈ 4 pp, diagonal 0.4 pp",
               f"estimate {res.get('estimate')}" + (f" (knots gate: {'keep' if res['knots']['gate_keep'] else 'exp'}"
                                                   f"{'; ' + '; '.join(res['knots']['gate']['reasons']) if res['knots']['gate']['reasons'] else ''})"
                                                   if res["knots"] else ""),
               "the LLM judges whether this panel fits the model; `heldout` freezes predictions and reads new patterns"]
    if g.transfer == "gamma":
        reasons.append("SDR: export needs --lum-fade LO,HI (from fade_report: the fade with no worse/invented rings at the dim "
                       "levels, LO at or above the dimmest measured grey) or --lum-fade keep")
    result.advice = {"default_policy_verdict": "judge_fit", "reasons": reasons}


def phase_heldout(s: Session, result: StageResult) -> None:
    from ..fald.profile import compare_predictions, params_from_dict, plan_heldout, predictions
    g = _geometry(s.st)
    fit_path = s.st["fald"].get("fit_path")
    if not fit_path or not Path(fit_path).exists():
        result.block("no_fit", "run the fit phase first")
        return
    params = params_from_dict(json.loads(Path(fit_path).read_text(encoding="utf-8"))["params"])
    pats = plan_heldout(g)
    pred = predictions(params, pats, g.canvas_meter(params))
    pred_path = _out_dir(s.ctx) / "heldout_predictions.json"
    atomic_write_text(pred_path, json.dumps({"frozen_at": time.time(), "meter": list(g.meter), "predictions": pred}, indent=1))
    result.add_artifact(pred_path)
    result.action(f"froze {len(pred)} predictions to {pred_path.name} BEFORE reading")
    reads = _run_patterns(s, "heldout", pats, result)
    if result.status != "ran":
        return
    score = compare_predictions(pats, reads, pred)
    result.metrics["heldout"] = {k: {kk: vv for kk, vv in v.items() if kk != "rows"} for k, v in score.items()}
    result.raw["heldout_rows"] = {k: v["rows"] for k, v in score.items()}
    s.st["fald"]["phases"]["heldout"] = {"status": "done", "at": time.time()}
    worst = max((v["mean_abs"] for v in score.values() if v.get("mean_abs") is not None), default=None)
    result.advice = {"default_policy_verdict": "judge_heldout",
                     "reasons": [f"never-fitted patterns vs frozen predictions: worst group mean |err| {worst:.2f}" if worst is not None else "nothing scored",
                                 "the LLM decides: export (the model describes this panel), refit with the held-out data folded in, or stop"]}


LUM_FADE_LO_TOL = 0.05     # LO may sit this far (relative) below the dimmest grey's RENDERED nits: the nominal plan level
                           # (0.5) renders one rounded 8-bit code higher (0.518) — typing the grey's level is not "below"


def export_estimate_params(fit: dict[str, Any], estimate: str) -> tuple[Optional[dict[str, Any]], str]:
    """(params dict, why) of the estimate ``export`` writes: "auto" = the fit's params (the knots gate's choice),
    "exp" / "knots" = that estimate (``params_exp`` / ``params_knots``; fit JSONs from before 2026-09-15 derive them
    from ``params`` + ``knots.est_knot_logw``). (None, reason) when the fit has no such estimate."""
    base = dict(fit["params"])
    kind = base.get("est_kind")
    if estimate == "auto":
        gate = (fit.get("knots") or {}).get("gate") or {}
        return base, "auto: the fit's choice" + (f" (knots gate keep={gate.get('keep')})" if gate else "")
    if estimate == "exp":
        if fit.get("params_exp"):
            return dict(fit["params_exp"]), "exp: params_exp"
        if kind == "exp":
            return base, "exp: the fit's params"
        if kind == "knots":
            return {**base, "est_kind": "exp", "est_knot_logw": []}, "exp: derived from the knots params (pre-gate fit JSON)"
        return None, f"no exponential estimate in the fit (est_kind {kind!r})"
    if estimate == "knots":
        if fit.get("params_knots"):
            return dict(fit["params_knots"]), "knots: params_knots"
        if kind == "knots":
            return base, "knots: the fit's params"
        logw = (fit.get("knots") or {}).get("est_knot_logw")
        if logw:
            return {**base, "est_kind": "knots", "est_knot_logw": list(logw)}, "knots: derived from knots.est_knot_logw (pre-gate fit JSON)"
        return None, "the fit has no knots estimate (refit with --knots auto or always)"
    return None, f"--estimate must be exp, knots or auto (got {estimate!r})"


def export_fade_report_key(fit: dict[str, Any], est_kind: Optional[str], fit_kind: Optional[str]) -> Optional[str]:
    """The fit-JSON key of the fade report describing the estimate being exported (``est_kind``): ``fade_report_<kind>``
    when the fit carries one, else ``fade_report`` when the fit's own estimate (``fit_kind``) is that estimate, else None
    (the only report there describes the other estimate)."""
    if est_kind and fit.get(f"fade_report_{est_kind}"):
        return f"fade_report_{est_kind}"
    if fit.get("fade_report") and (est_kind is None or fit_kind == est_kind):
        return "fade_report"
    return None


def export_dimmest_grey(fit: dict[str, Any], *, est_kind: Optional[str] = None, fit_kind: Optional[str] = None,
                        run_fald_dir: Optional[Path] = None) -> tuple[Optional[float], str]:
    """(the dimmest measured grey field in RENDERED nits, where it came from). In order: the fade report of the exported
    estimate; the by_level rows' rendered_nits; the by_level NOMINAL levels rendered through the fit's own transfer (fit
    JSONs from before 2026-09-15 carry neither); the run's measured ratio patterns (their field codes). (None, "none")
    when nothing is derivable."""
    import numpy as np
    from ..fald.profile import params_from_dict
    key = export_fade_report_key(fit, est_kind, fit_kind)
    fr = fit.get(key) if key else None
    if fr and fr.get("dimmest_grey_nits") is not None:
        return float(fr["dimmest_grey_nits"]), key
    rows = fit.get("by_level") or []
    lv = [r.get("rendered_nits") for r in rows if r.get("rendered_nits") is not None]
    if lv:
        return float(min(lv)), "by_level.rendered_nits"
    prm = None
    try:
        prm = params_from_dict(fit["params"])
    except Exception:  # noqa: BLE001 - an unreadable params block leaves only the phase files
        prm = None
    nominal = [float(r["nits"]) for r in rows if r.get("nits") is not None and float(r["nits"]) > 0]
    if nominal and prm is not None:
        rendered = [float(prm.code_to_nits(np.array([prm.nits_to_code(n)]))[0]) for n in nominal]
        return float(min(rendered)), "by_level nominal levels rendered through the fit's transfer"
    if run_fald_dir is not None and prm is not None:
        found = []
        for ph in ("rings", "augment", "augment_id", "heldout"):
            f = Path(run_fald_dir) / f"{ph}.json"
            if not f.exists():
                continue
            try:
                pats, reads = _patterns_from_file(f), _reads_from_file(f)
            except (OSError, ValueError, KeyError):
                continue
            for p in pats:
                rd = reads.get(p.name)
                if p.kind != "ratio" or rd is None or rd.y is None or p.meta.get("nits") is None:
                    continue
                code = (p.meta["base_code"],) * 3 if p.meta.get("base_code") is not None else tuple(p.shapes[0][0])
                if code[0] == code[1] == code[2]:
                    found.append(float(np.max(prm.code_to_nits(np.array(code, dtype=float)))))
        if found:
            return float(min(found)), "the run's measured ratio patterns"
    return None, "none"


def export_out_dir(out: Optional[str], short: str, mode: str) -> Path:
    """The export directory: ``--out`` as given (a relative ``results/...`` is the DLC folder's ``results``, not the
    shell's current directory's), else ``<DLC>/results/fald_profile_<name>_<mode>_<date>``."""
    from ..paths import PROJECT_DIR
    if not out:
        return PROJECT_DIR / "results" / f"fald_profile_{short}_{mode}_{time.strftime('%Y-%m-%d')}"
    p = Path(out)
    if not p.is_absolute() and p.parts and p.parts[0].lower() == "results":
        return PROJECT_DIR / p
    return p


def export_overwrite_refusal(bin_path: Path, own_bin: Optional[str], overwrite: bool) -> Optional[str]:
    """Why an export must not write ``bin_path`` (None = it may): a panel file there that this run did not write (its
    ``bin_path``) is another run's — the owner may be using it — and is replaced only with ``--overwrite``. A re-export of
    this run's own file (another fade, another estimate) replaces it."""
    if overwrite or not Path(bin_path).exists():
        return None
    if own_bin and Path(own_bin).resolve() == Path(bin_path).resolve():
        return None
    return (f"{bin_path} already exists and was not written by this run: pass --overwrite to replace it, or --name / "
            "--out for a file of its own")


def phase_export(s: Session, result: StageResult) -> None:
    from ..fald.export import export_panel_params
    from ..fald.model import FaldModel
    from ..fald.profile import params_from_dict
    fit_path = s.st["fald"].get("fit_path")
    if not fit_path or not Path(fit_path).exists():
        result.block("no_fit", "run the fit phase first")
        return
    fit = json.loads(Path(fit_path).read_text(encoding="utf-8"))
    estimate = str(getattr(s.args, "estimate", None) or "auto")
    fit_kind = fit.get("estimate") or (fit.get("params") or {}).get("est_kind")      # the fit's own (gate) choice
    chosen, why = export_estimate_params(fit, estimate)
    if chosen is None:
        result.block("estimate_unavailable", why)
        return
    est_kind = chosen.get("est_kind")
    fit["params"] = chosen
    fit["estimate_chosen"] = {"requested": estimate, "est_kind": est_kind,
                              "gate_keep": (fit.get("knots") or {}).get("gate_keep"), "by": why}
    report_key = export_fade_report_key(fit, est_kind, fit_kind)
    params = params_from_dict(fit["params"])
    gamma = params.transfer == "gamma"
    dim, dim_src = (export_dimmest_grey(fit, est_kind=est_kind, fit_kind=fit_kind, run_fald_dir=_out_dir(s.ctx))
                    if gamma else (None, "none"))
    fit["estimate_override"] = None
    if estimate != "auto" and est_kind != fit_kind:
        fit["estimate_override"] = {"requested": estimate, "exported": est_kind, "fit_choice": fit_kind,
                                    "gate_keep": (fit.get("knots") or {}).get("gate_keep"), "fade_report_used": report_key}
        result.note(f"--estimate {estimate} overrides the fit's choice ({fit_kind}); fade evidence: {report_key or 'none for this estimate'}")
    if report_key and report_key != "fade_report":
        fit["fade_report"] = fit[report_key]                 # the exported JSON's fade evidence describes what it exports
    elif report_key is None and fit.get("fade_report"):
        fit["fade_report_mismatched"] = fit.pop("fade_report")
    result.action(f"estimate: {est_kind} ({why})")
    lum = getattr(s.args, "lum_fade", None)
    if gamma:
        result.metrics["dimmest_grey_nits"] = dim
        result.metrics["dimmest_grey_source"] = dim_src
    if lum is None or not str(lum).strip():
        if gamma:
            result.block("lum_fade_required", "SDR (gamma) panel file: choose the pixel-luminance fade from the fit's fade_report "
                         "(per rendered grey level: mean |ring| with the layer on, n_worse, harm, invented per candidate fade) — "
                         "--lum-fade LO,HI" + (f" with LO >= the dimmest measured grey ({dim:.3g} nits)" if dim else "")
                         + f", or --lum-fade keep (the fit's {params.lum_fade_lo:g},{params.lum_fade_hi:g})")
            return
    elif str(lum).strip().lower() == "keep":
        fit["lum_fade_chosen"] = {"lo": params.lum_fade_lo, "hi": params.lum_fade_hi, "by": "--lum-fade keep (LLM seam)"}
        result.action(f"pixel-luminance fade kept at {params.lum_fade_lo:g}..{params.lum_fade_hi:g} nits (--lum-fade keep)")
        if gamma and dim is None:
            result.note("the dimmest measured grey is not derivable from the fit / run: the kept fade's LO is unchecked")
        elif dim is not None and params.lum_fade_lo < dim * (1.0 - LUM_FADE_LO_TOL):
            result.note(f"kept fade LO {params.lum_fade_lo:g} nits is below the dimmest measured grey ({dim:.3g} nits): the "
                        "correction runs (weakly) on levels no read constrained")
    else:
        from dataclasses import replace as _replace
        try:
            lo, hi = (float(v) for v in str(lum).split(","))
        except ValueError:
            result.block("lum_fade_arg", "--lum-fade takes LO,HI (as-if-white nits) or keep")
            return
        if not (0.0 <= lo < hi):
            result.block("lum_fade_arg", "--lum-fade LO,HI needs 0 <= LO < HI (as-if-white nits of the pixel's own level)")
            return
        if gamma:
            if dim is None:
                result.block("lum_fade_unverifiable", "the dimmest measured grey is not derivable (no fade_report, no by_level "
                             "levels, no measured ratio patterns in the run): LO cannot be checked against the data — refit "
                             "(the fit writes the fade_report) or pass --lum-fade keep")
                return
            if lo < dim * (1.0 - LUM_FADE_LO_TOL):
                result.block("lum_fade_below_data", f"--lum-fade LO {lo:g} nits is below the dimmest measured grey ({dim:.3g} nits "
                             f"rendered, from {dim_src}): the correction would run on levels no read constrained — LO >= that grey")
                return
        params = _replace(params, lum_fade_lo=lo, lum_fade_hi=hi)
        fit["params"]["lum_fade_lo"], fit["params"]["lum_fade_hi"] = lo, hi
        fit["lum_fade_chosen"] = {"lo": lo, "hi": hi, "by": "LLM seam from the fit's fade_report / by_level report"}
        result.action(f"pixel-luminance fade set to {lo:g}..{hi:g} nits")
    # the default name carries the run's id: two runs on one day no longer write the same results/ file
    short = s.args.name or f"panel_{s.ctx.root.name}"
    mode = str(s.st["fald"].get("mode") or "HDR").lower()
    out_dir = export_out_dir(s.args.out, short, mode)
    out_dir.mkdir(parents=True, exist_ok=True)
    bin_path = (out_dir / f"{short}_{mode}_fald_panel.bin").resolve()
    why = export_overwrite_refusal(bin_path, s.st["fald"].get("bin_path"), bool(getattr(s.args, "overwrite", False)))
    if why:
        result.block("export_exists", why)
        return
    # the lattice is the MONITOR's frame (fractional zone pitch, docs/fald-fractional-pitch.md), not the model canvas
    # choose_scale rendered the fit on (they differ whenever the frame has no integer-cell canvas)
    geo = s.st["fald"].get("geometry") or {}
    frame = (int(geo["width"]), int(geo["height"])) if geo.get("width") and geo.get("height") else None
    info = export_panel_params(FaldModel(params), bin_path, frame=frame, require_runtime_compat=True)
    if info["lattice"]["fractional"]:
        fw, fh = info["lattice"]["frame_px"]
        result.note(f"fractional zone pitch: the panel file carries the {fw}x{fh}-px lattice extent (word 31) — "
                    "needs a DesktopLUT build from 2026-10-19 on (older builds refuse it)")
    if info.get("boost_in_file"):
        result.note(f"black-frame LED boost LUT ({info['boost_lut_steps']} steps) written into the panel file (FLD4, work guide "
                    "C12): needs a DesktopLUT build from 2026-09-18 on — older builds refuse the FLD4 magic (deliberately: they "
                    "would run these kernels without the boost term)")
    json_path = out_dir / f"{short}_{mode}_fald_fit_result.json"
    atomic_write_text(json_path, json.dumps({**fit, "params": fit["params"], "exported_bin": str(bin_path), "export_info": info}, indent=1, default=str))
    result.add_artifact(bin_path)
    result.add_artifact(json_path)
    result.metrics.update({"bin": str(bin_path), "fit_json": str(json_path), "format": info["format"], "bytes": info["bytes"],
                           "boost_in_file": bool(info.get("boost_in_file")), "boost_lut_steps": int(info.get("boost_lut_steps") or 0),
                           "transfer": params.transfer, "white_nits": params.white_nits, "estimate": params.est_kind,
                           "lum_fade": [params.lum_fade_lo, params.lum_fade_hi]})
    s.st["fald"]["bin_path"] = str(bin_path)
    s.st["fald"]["export_fit_json"] = str(Path(json_path).resolve())
    s.st["fald"]["phases"]["export"] = {"status": "done", "at": time.time()}
    if params.transfer != "pq":
        result.note("SDR (gamma) panel file, FLD3: applies on the DesktopLUT SDR (ACM) FALD row (builds from 2026-09-14, "
                    "work guide P7); older builds refuse the FLD3 magic, and any build refuses it on an HDR monitor")
    result.advice = {"default_policy_verdict": "proceed_to_verify",
                     "reasons": [f"{info['format']} written ({info['bytes']} bytes); verify reads OFF / identity / ON on this unit"]}


def phase_augment(s: Session, result: StageResult) -> None:
    """Near-field + dim-end patterns (profile.plan_augment), each read with the layer OFF and in IDENTITY (the layer on,
    debug 4 — the awake overlay without the correction), interleaved. SDR 2026-09-14: the verify data showed ring
    ratios differing between OFF and identity by up to 2.6 pp at 5 nits (HDR: none) — the regime the layer runs in
    is identity, so the fit must be able to use it. Without an exported panel file only OFF is read.

    Every read first waits for the overlay path it needs (:class:`OverlayTracker`: OFF = asleep, identity = awake);
    OFF / identity alternate their order per pattern and an OFF/ID outlier is re-read (:func:`_run_patterns`)."""
    from ..fald.profile import plan_augment, ref_means
    g = _geometry(s.st)
    mode = str(s.st["fald"].get("mode") or "HDR")
    mon = s.args.monitor
    ctl = s.controller
    bin_path = s.st["fald"].get("bin_path")
    states: tuple = ("off",)
    if bin_path:
        try:
            ctl.call("runtime.set_fald_params", {"monitor": mon, "mode": mode, "params_path": bin_path})
            states = ("off", "id")
        except Exception as exc:  # noqa: BLE001
            result.anomaly("identity_unavailable", f"runtime.set_fald_params refused ({exc}) — reading layer-OFF only", "medium")
    else:
        result.note("no exported panel file yet: identity (awake overlay) reads skipped")
    # the run record names the states of the CURRENT augment from the start (a cancelled / failed run included): the
    # fit's --augment-regime auto trusts augment_id.json only when this augment read identity
    s.st["fald"]["phases"]["augment"] = {"status": "running", "at": time.time(), "states": list(states)}
    fid = _phase_file(s.ctx, "augment_id")
    if "id" not in states and fid.exists():
        stale = fid.with_name("augment_id.stale.json")
        fid.replace(stale)
        result.anomaly("stale_identity_file", f"this augment reads layer-OFF only, so the identity reads of an EARLIER augment no longer "
                       f"match it: augment_id.json moved to {stale.name} (the fit will not use it)", "medium")

    overlay = OverlayTracker(s, mon, mode)
    meta: dict[str, Any] = {}

    def set_state(state):
        overlay.set(state)
        meta.update(overlay.file_meta())

    pats = plan_augment(g)
    try:
        out = _run_patterns(s, "augment", pats, result, states=states, set_state=set_state, file_meta=meta)
    finally:
        try:
            ctl.set_layers(mon, mode, fald=False)
        except Exception as exc:  # noqa: BLE001
            result.anomaly("fald_left_on", f"layers.set fald=false failed: {exc} — switch the FALD layer off by hand", "high")
        if len(states) > 1:
            try:
                ctl.call("runtime.fald_debug", {"monitor": mon, "mode": mode, "debug_mode": 0})
            except Exception:  # noqa: BLE001
                pass
        overlay.restore()
    overlay.report(result, "augment")
    if result.status != "ran":
        return
    by_state = out if len(states) > 1 else {"off": out}
    refs = {st: ref_means(pats, rd, other=next((o for k, o in by_state.items() if k != st), None)) for st, rd in by_state.items()}
    groups: dict[str, dict[str, list]] = {}
    for p in pats:
        if p.kind != "ratio":
            continue
        row = {}
        for st, rd in by_state.items():
            r, ref = rd.get(p.name), refs[st].get(p.ref or "")
            if r is not None and r.y is not None and ref:
                row[st] = 100.0 * (r.y / ref - 1.0)
        groups.setdefault(p.group, {}).setdefault("rows", []).append({"name": p.name, **{k: round(v, 2) for k, v in row.items()}})
    summary = {}
    for grp, gd in groups.items():
        rows = gd["rows"]
        off = [r["off"] for r in rows if "off" in r]
        entry = {"n": len(rows), "mean_abs_ring_off_pp": round(float(sum(abs(v) for v in off) / len(off)), 2) if off else None}
        diffs = [r["id"] - r["off"] for r in rows if "id" in r and "off" in r]
        if diffs:
            entry["mean_id_minus_off_pp"] = round(sum(diffs) / len(diffs), 2)
            entry["max_abs_id_minus_off_pp"] = round(max(abs(d) for d in diffs), 2)
        summary[grp] = entry
    result.metrics["groups"] = summary
    result.raw["rows"] = {grp: gd["rows"] for grp, gd in groups.items()}
    result.metrics["states"] = list(states)
    s.st["fald"]["phases"]["augment"] = {"status": "done", "at": time.time(), "states": list(states),
                                         "off_overlay": overlay.off_overlay()}
    result.advice = {"default_policy_verdict": "judge_regime_then_fit",
                     "reasons": ["compare ring ratios OFF vs identity per group: `fit` uses the identity reads by default "
                                 "(--augment-regime auto → id when this augment read identity completely; the layer runs on the awake "
                                 "overlay); --augment-regime off forces the layer-OFF reads",
                                 "then `fit` (the by_level report is the evidence for --lum-fade at export)"]}


def acm_off_anomaly(mode: str, mon: dict[str, Any]) -> Optional[tuple[str, str, str]]:
    """(code, message, severity) when an SDR run's monitor is not in ACM SDR, else None.

    Builds from 2026-09-14 (work guide C8) read ACM through DisplayConfig and say so with
    ``color_mode_source``; on those a plain ``SDR`` means ACM really is off, so the FP16 overlay (and the
    SDR FALD layer this pass profiles for) cannot run — high. Older builds read the DXGI output colour
    space, which never changes with ACM, so there ``SDR`` is advisory — medium."""
    if str(mode).upper() != "SDR" or str(mon.get("color_space") or "") != "SDR":
        return None
    if mon.get("color_mode_source"):
        return ("acm_off", "the pipe reports SDR with Windows ACM OFF: DesktopLUT's FP16 overlay path (and the SDR FALD "
                "layer this pass profiles for) needs 'Automatically manage color for apps' on — turn it on and re-run "
                "preflight", "high")
    return ("acm_off", "the pipe reports SDR; this DesktopLUT build reads the DXGI output colour space, which does not "
            "change with ACM (work guide C8, fixed 2026-09-14): with ACM verified on by the user this flag is a false "
            "positive — confirm 'Automatically manage color for apps' is on", "medium")


def fld4_refused_reason(controller, monitor: int, mode: str, bin_path: str) -> str | None:
    """An FLD4 panel file (black-frame LED boost, 2026-09-18) on a DesktopLUT build from before it: the pipe ACCEPTS the
    path (its peek cannot classify the magic), the loader then refuses the file and the layer never runs — every
    "ON" read would silently be an OFF read. After `runtime.set_fald_params`, a file that carries the boost block must
    show up as ``layers[<mon>:<mode>].fald_boost_in_file == True``; anything else is a reason to stop (None = fine)."""
    try:
        magic = Path(bin_path).read_bytes()[:4]
    except OSError as exc:
        return f"cannot read {bin_path}: {exc}"
    if magic != b"4DLF":                                  # little-endian 0x464C4434 'FLD4'
        return None
    try:
        layers = (controller.call("state.get", {}).get("layers") or {}).get(f"{monitor}:{mode}") or {}
    except Exception as exc:  # noqa: BLE001
        return f"state.get failed ({exc}): cannot confirm the running build reads FLD4"
    if layers.get("fald_boost_in_file") is True:
        return None
    return ("the panel file is FLD4 (it carries the black-frame boost) but the running DesktopLUT does not report "
            "`fald_boost_in_file` — a build from before 2026-09-18 accepts the path and then refuses the file: the layer "
            "would not run and every ON read would be an OFF read. Restart DesktopLUT on the C12 build")


def zone_rule_dump_check(controller, monitor: int, mode: str, bin_path: str, dump_dir: Path, *, sleep, now,
                         timeout_s: float = 4.0) -> tuple[str, str | None]:
    """A panel file with the boost zone rule 1 (LIT-or-MEAN, C12b) on a build from before C12b is NOT refused: the old
    loader ignores the word and the layer silently applies the legacy rule (``state.get`` cannot tell either). The only
    evidence is a dump — call this with the layer ON: it asks for a ``runtime.fald_dump`` into ``dump_dir`` and holds
    ``fald_dump.txt`` against the file (:func:`dlc.fald.panelfile.dump_zone_rule_reason`). Returns (status, reason):
    ``("n/a", None)`` the file has no rule 1 · ``("ok", None)`` · ``("legacy", reason)`` a deterministic mismatch ·
    ``("unconfirmed", reason)`` no dump could be read (for the LLM to judge, not a verdict)."""
    from ..fald.panelfile import BOOST_RULE_MEAN, dump_zone_rule_reason, read_dump_meta, read_panel_file
    try:
        panel = read_panel_file(bin_path)
    except (OSError, ValueError) as exc:
        return "unconfirmed", f"cannot read {bin_path}: {exc}"
    if not panel.get("hasBoost") or int(panel.get("boostRule", 0)) != BOOST_RULE_MEAN:
        return "n/a", None
    dump_dir = Path(dump_dir)
    dump_dir.mkdir(parents=True, exist_ok=True)
    txt = dump_dir / "fald_dump.txt"
    try:
        txt.unlink()
    except OSError:
        pass
    try:
        controller.call("runtime.fald_dump", {"monitor": monitor, "mode": mode, "dir": str(dump_dir)})
    except Exception as exc:  # noqa: BLE001
        return "unconfirmed", f"runtime.fald_dump refused ({exc}): the zone rule the running build applies is unconfirmed"
    t0 = now()
    while True:
        try:
            if txt.exists() and "\nparams " in txt.read_text(encoding="utf-8", errors="replace"):   # the last line DumpFields writes
                break
        except OSError:
            pass
        if now() - t0 >= timeout_s:
            return "unconfirmed", (f"no fald_dump.txt in {dump_dir} after {timeout_s:g} s (the layer did not run a frame?): the "
                                   "zone rule the running build applies is unconfirmed")
        sleep(0.1)
    why = dump_zone_rule_reason(panel, read_dump_meta(txt))
    return ("legacy", why) if why else ("ok", None)


def phase_verify(s: Session, result: StageResult) -> None:
    from ..fald.correct import correct_image, shader_model
    from ..fald.model import FaldModel
    from ..fald.profile import params_from_dict, plan_verify, plan_verify_extended, ref_means
    g = _geometry(s.st)
    mode = str(s.st["fald"].get("mode") or "HDR")
    # --bin / --fit-json: read the SAME verify patterns through another panel file (e.g. the research file) for an
    # A/B on this unit; the model columns then come from that file's fit JSON (none given = no model columns)
    alt_bin = getattr(s.args, "bin", None)
    bin_path = str(Path(alt_bin).resolve()) if alt_bin else s.st["fald"].get("bin_path")
    if not bin_path:
        result.block("no_bin", "run the export phase first")
        return
    # the exported copy of the fit carries the fade chosen at export (--lum-fade); the model columns must use it
    fit_src = getattr(s.args, "fit_json", None) or (None if alt_bin else (s.st["fald"].get("export_fit_json") or s.st["fald"].get("fit_path")))
    if not fit_src:
        result.block("no_fit_json", "--bin needs --fit-json (the fit result that file was exported from) for the model columns")
        return
    fit = json.loads(Path(fit_src).read_text(encoding="utf-8"))
    params = params_from_dict(fit["params"])
    result.metrics["bin"] = bin_path
    result.metrics["fit_json"] = str(fit_src)
    model = FaldModel(params)
    # The shader runs what the FILE carries: the fit's own export holds its boost LUT (FLD4, C12); an older / foreign
    # --bin without the block corrects boost-blind while the panel still boosts — the ON prediction must say so.
    boost_in_bin = True
    if params.boost_lut:
        try:
            from ..fald.panelfile import read_panel_file
            boost_in_bin = bool(read_panel_file(bin_path).get("hasBoost"))
        except (OSError, ValueError):
            boost_in_bin = True              # unreadable here (the layer call below reports a bad file): assume the fit's export
        if not boost_in_bin:
            result.note("the fit carries a black-frame LED boost LUT but the panel file does not (an export from before C12): "
                        "the ON predictions use the boost-blind correction seen through the boosted panel")
    result.metrics["boost_in_bin"] = bool(boost_in_bin and params.boost_lut)
    shader = shader_model(model, boost_in_file=boost_in_bin)
    ctl = s.controller
    try:
        r = ctl.call("runtime.set_fald_params", {"monitor": s.args.monitor, "mode": mode, "params_path": bin_path})
        result.raw["set_fald_params"] = r
    except Exception as exc:  # noqa: BLE001
        result.block("layer_unavailable", f"runtime.set_fald_params refused: {exc} (a DesktopLUT build before the 2026-09-14 "
                     "SDR/ACM port, DWM hook mode, or a panel file whose transfer does not match the mode)")
        return
    why = None if s.simulated else fld4_refused_reason(ctl, s.args.monitor, mode, bin_path)
    if why:
        result.block("layer_unavailable", why)
        return

    # OFF = asleep overlay, identity (debug 4) / ON = awake: every read waits for its path (OverlayTracker); the
    # OFF / ID / ON order alternates per pattern (off,id,on / on,id,off) so drift and the switch history cancel.
    # The reads go through _run_patterns: written incrementally (verify<tag>_reads*.json), check-ins, cancel, and an
    # interrupted verify of the same patterns through the same panel file at the same sensor position RESUMES.
    overlay = OverlayTracker(s, s.args.monitor, mode)
    missing: list = []
    pats = plan_verify_extended(g, missing=missing) if getattr(s.args, "extended", False) else plan_verify(g)
    if missing:
        result.metrics["verify_ext_missing"] = missing
        result.anomaly("verify_roles_missing", f"the extended verify set cannot draw {len(missing)} role(s) at this geometry / meter: "
                       f"{missing}", "medium")
    order = ("off", "id", "on")
    zr: dict[str, Any] = {"status": None, "why": None}      # boost zone rule 1 (C12b) vs the running build: checked once, at the first ON
    meta: dict[str, Any] = {"bin": bin_path}

    def set_state(state):
        overlay.set(state)
        meta.update(overlay.file_meta())
        if state == "on" and zr["status"] is None and not s.simulated:
            zr["status"], zr["why"] = zone_rule_dump_check(ctl, s.args.monitor, mode, bin_path, _out_dir(s.ctx) / "verify_zone_rule_dump",
                                                           sleep=s.sleep, now=s.now)
            result.metrics["zone_rule_check"] = zr["status"]
            if zr["status"] == "unconfirmed":
                result.anomaly("zone_rule_unconfirmed", str(zr["why"]), "medium")

    tag = ("_ext" if getattr(s.args, "extended", False) else "")
    stem = f"verify{tag}" if not alt_bin else f"verify{tag}_{Path(bin_path).stem}"
    try:
        by_state = _run_patterns(s, f"{stem}_reads", pats, result, states=order, set_state=set_state, file_meta=meta,
                                 resume=True, resume_key=bin_path, stop=lambda: zr["status"] == "legacy")
    finally:
        try:
            ctl.set_layers(s.args.monitor, mode, fald=False)          # the layer OFF first, whatever else fails
        except Exception as exc:  # noqa: BLE001
            result.anomaly("fald_left_on", f"layers.set fald=false failed: {exc} — switch the FALD layer off by hand", "high")
        try:
            ctl.call("runtime.fald_debug", {"monitor": s.args.monitor, "mode": mode, "debug_mode": 0})
        except Exception:  # noqa: BLE001
            pass
        overlay.restore()
    if zr["status"] == "legacy":
        # deterministic: the file says rule 1, the exe's dump has no / another rule — every ON read is the wrong layer
        result.block("layer_unavailable", str(zr["why"]))
    cm = g.canvas_meter(params)
    rows = []
    for p in pats:
        got = {st: by_state[st].get(p.name) for st in order}
        if not any(got.values()):
            continue
        img = model.render(p.shapes)
        pred_off = float(model.meter_img(img, cm).sum())
        pred_on = float(model.meter_img(correct_image(shader, img)["req"], cm).sum())
        y = {st: (got[st].y if got[st] is not None else None) for st in order}
        rows.append({"name": p.name, "kind": p.kind, "ref": p.ref, "off": y["off"], "id": y["id"], "on": y["on"],
                     "pred_off": pred_off, "pred_on": pred_on, "meta": p.meta})
    overlay.report(result, "verify")
    # scorecard: ring ratios ON/flat vs ID/flat (the layer's job is ON/flat → 1)
    flats = {r["name"]: r for r in rows if r["kind"] == "aux"}
    card = []
    for r in rows:
        f = flats.get(r["ref"] or "")
        if r["kind"] != "ratio" or not f or not all(f.get(k) for k in ("off", "id", "on")) or not all(r.get(k) for k in ("off", "id", "on")):
            continue
        card.append({"name": r["name"], "off_vs_flat": r["off"] / f["off"] - 1.0, "id_vs_flat": r["id"] / f["id"] - 1.0,
                     "on_vs_flat": r["on"] / f["on"] - 1.0, "model_off": r["pred_off"] / f["pred_off"] - 1.0,
                     "model_on": r["pred_on"] / f["pred_on"] - 1.0})
    vpath = _out_dir(s.ctx) / f"{stem}.json"
    atomic_write_text(vpath, json.dumps({"rows": rows, "scorecard": card, **overlay.file_meta()}, indent=1, default=float))
    result.add_artifact(vpath)
    result.metrics["scorecard"] = card
    if card:
        result.metrics["mean_abs_on_vs_flat"] = sum(abs(c["on_vs_flat"]) for c in card) / len(card)
        result.metrics["mean_abs_id_vs_flat"] = sum(abs(c["id_vs_flat"]) for c in card) / len(card)
        result.metrics["flat_on_over_id"] = {n: (f["on"] / f["id"] if f.get("id") else None) for n, f in flats.items()}
    s.st["fald"]["phases"]["verify"] = {"status": "done" if result.status == "ran" else result.status, "at": time.time()}
    result.advice = {"default_policy_verdict": "judge_verify",
                     "reasons": ["ON/flat should be ≈ 0 where ID/flat is the raw ring; flats ON/ID ≈ 1.000 (identity baseline, law 2)",
                                 "the LLM + owner eye decide whether this panel file ships"]}


def phase_restore(s: Session, result: StageResult) -> None:
    ctl = s.controller
    mode = str(s.st["fald"].get("mode") or "HDR")
    try:
        ctl.set_layers(s.args.monitor, mode, fald=False)
    except Exception:  # noqa: BLE001
        pass
    # None = unknown (a run recorded before the flag existed, or an enter that failed client-side and
    # may still have landed): attempt the restore as before.
    entered = s.st["fald"].get("entered")
    result.metrics["entered_calibration"] = entered
    if entered is False:
        # A --no-native run never entered calibration mode (or an earlier restore already exited it): there is no
        # DesktopLUT capture to put back. Calling exit(restore_snapshot=True) anyway would read restored:false on a
        # fixed server and raise a FALSE stack_not_restored alarm — and on a pre-fix server it could restore a stale
        # snapshot from an EARLIER run over the user's current setup.
        result.metrics["stack_restored"] = None
        result.action("no calibration session to leave (this run never entered calibration mode, or already left it); "
                      "the FALD layer was switched off")
        s.st["fald"]["phases"]["restore"] = {"status": "done", "at": time.time()}
        result.advice = {"default_policy_verdict": "done",
                         "reasons": ["no calibration snapshot was taken by this run — nothing to restore over the pipe"]}
        return
    try:
        # Asked only while DesktopLUT holds an open session / capture (_common.request_snapshot_restore): a
        # restarted DesktopLUT or an already-exited session has nothing of this pass, and a build predating the
        # snapshot store would otherwise "restore" its stale slot from an EARLIER run.
        report = _common.request_snapshot_restore(ctl, entered=entered, monitor=s.args.monitor,
                                                  stale_tell=s.st["fald"].get("stale_tell"))
        if report.get("requested"):
            result.raw["calibration_exit"] = {k: report.get(k) for k in ("restored", "restored_monitors", "unrestored")}
        s.st["fald"]["entered"] = False
        # `restored` is the server SAYING it put the snapshot back. Believing the call returned is how a lost stack
        # reads as a clean finish — the user's whole FALD configuration (panel file, pedestal mode, temporal,
        # starfield) comes back this way and no other, because the flow only ever switches the layer off.
        result.metrics["stack_restored"] = report["restored"] is True
        result.metrics["snapshot_restore"] = report
        if report["complete"]:
            result.action("left calibration mode (user stack restored)")
        else:
            result.action("left calibration mode")
            result.anomaly(
                "stack_not_restored",
                report["summary"] + " — the MHC profile, white balance, 3D LUT and FALD configuration of what was not "
                "restored are still in their cleared state",
                "high",
            )
    except Exception as exc:  # noqa: BLE001
        result.metrics["stack_restored"] = False
        result.anomaly("restore_failed", f"calibration.exit failed: {exc}", "high")
    s.st["fald"]["phases"]["restore"] = {"status": "done", "at": time.time()}
    restored_ok = result.metrics.get("stack_restored") is True
    result.advice = {
        "default_policy_verdict": "done",
        "reasons": ["stack restored"] if restored_ok
        else ["the stack was NOT (fully) restored — tell the user before calling this done"],
    }
    # the dispatcher's _judge_on_high turns a high anomaly above into judge_restore


# ----------------------------------------------------------------------------- entry
def monitor_given(argv: Optional[list[str]]) -> bool:
    """Whether ``--monitor`` was on the command line (argparse cannot tell an explicit 0 from its default 0)."""
    args = list(sys.argv[1:] if argv is None else argv)
    return any(a == "--monitor" or a.startswith("--monitor=") for a in args)


def _resolve_monitor(args, st: dict[str, Any], result: StageResult) -> bool:
    """Every phase after preflight runs on the monitor preflight profiled (``st["fald"]["monitor"]``): a phase called
    without ``--monitor`` takes it (the base parser's default 0 is not a choice — on a run profiled on monitor 1 every
    later phase used to switch monitor 0's layers and read through it); an explicit ``--monitor`` that disagrees is
    refused. ``args.monitor_explicit`` = the CLI said so (:func:`main`); absent (a programmatic caller) = ``args.monitor``
    is the caller's choice. A run recorded before the monitor was (no ``monitor``) keeps ``args.monitor``."""
    recorded = st["fald"].get("monitor")
    if recorded is None:
        return True
    recorded = int(recorded)
    explicit = getattr(args, "monitor_explicit", None)
    if explicit is None:
        explicit = getattr(args, "monitor", None) is not None
    current = getattr(args, "monitor", None)
    if explicit and current is not None and int(current) != recorded:
        result.block("monitor_mismatch", f"--monitor {current} but this run was profiled on monitor {recorded} (preflight): "
                     f"drop --monitor (every phase follows the run's monitor) or start a new run for monitor {current}")
        return False
    if current is None or int(current) != recorded:
        result.note(f"monitor {recorded} (the run's, recorded at preflight; --monitor not given)")
    args.monitor = recorded
    result.metrics.setdefault("monitor", recorded)
    return True


def build(args, ctx: RunContext) -> StageResult:
    phase = args.phase
    result = StageResult(f"{STAGE}-{phase}")        # no ":" — on Windows it would write an NTFS alternate data stream
    st = _state(ctx)
    if phase == "preflight":
        phase_preflight(args, ctx, st, result)
        _judge_on_high(phase, result)
        _save(ctx, st)
        return result
    if "geometry" not in st["fald"]:
        result.block("no_preflight", "run --phase preflight first (it records the panel geometry and enters the native state)")
        return result
    if not _resolve_monitor(args, st, result):
        return result
    if phase == "aid":
        phase_aid(args, ctx, st, result)
        return result
    if _inherited_skip(st, result, phase):           # before any session: nothing shown, no meter opened
        _save(ctx, st)
        return result
    need_meter = phase in MEASURE_PHASES
    try:
        s = _open_session(args, ctx, st, need_meter=need_meter)
    except Exception as exc:  # noqa: BLE001
        result.fail("session", f"{type(exc).__name__}: {exc}")
        return result
    try:
        fn = {"register": phase_register, "grid": phase_grid, "drive": phase_drive, "leak": phase_leak, "rings": phase_rings,
              "augment": phase_augment,
              "fit": phase_fit, "heldout": phase_heldout, "export": phase_export, "verify": phase_verify, "restore": phase_restore}[phase]
        fn(s, result)
    except Exception as exc:  # noqa: BLE001
        result.fail("phase_error", f"{type(exc).__name__}: {exc}")
    finally:
        s.close()
        for code, detail, severity in st["fald"].pop("_pending_anomalies", None) or []:
            result.anomaly(code, detail, severity)
        for key, value in (st["fald"].pop("_pending_metrics", None) or {}).items():
            result.metrics.setdefault(key, value)
        _judge_on_high(phase, result)
        _save(ctx, st)
    return result


def main(argv: list[str] | None = None) -> int:
    parser = _common.base_parser("DLC fald-profile: meter-only mini-LED local-dimming panel profiling (one phase per call)")
    parser.add_argument("--phase", required=True, choices=PHASES)
    parser.add_argument("--zones", default=None, help="spec-sheet zone grid COLSxROWS (preflight; REQUIRED for a new run — no default)")
    parser.add_argument("--inherit", default=None, metavar="RUN_DIR",
                        help="preflight: inherit a completed run's panel geometry (registered sensor, K_true, aperture, tmin) "
                             "for an SDR run of the same display, meter unmoved: register / grid / leak are skipped")
    parser.add_argument("--express", action="store_true", help="preflight: thinned plans (~16 min of reads instead of ~21 on the "
                        "PA32; Stage A/B identifiable, held-out set and verify kept whole) — remembered by the run")
    parser.add_argument("--write-identity-panel", default=None, dest="write_identity_panel", metavar="PATH",
                        help="preflight: also write an IDENTITY panel file (gain 1..1, tmin 0) for this geometry to PATH")
    parser.add_argument("--knot-smooth", default="off", choices=("off", "cv"), dest="knot_smooth",
                        help="fit: the knots' second-difference smoothness weight, chosen by K-fold CV on training reads (cv)")
    parser.add_argument("--diagonal-in", type=float, default=None, dest="diagonal_in", help="panel diagonal in inches (preflight)")
    parser.add_argument("--px-mm", type=float, default=None, dest="px_mm", help="pixel pitch in mm (alternative to --diagonal-in)")
    parser.add_argument("--meter", default=None, help="nominal sensor position X,Y px (preflight; default: near the centre, inside one cell)")
    parser.add_argument("--bit-depth", type=int, default=None, dest="bit_depth", help="daemon code depth (default 10 HDR / 8 SDR)")
    parser.add_argument("--white-nits", type=float, default=None, dest="white_nits", help="expected full-field white (plan levels; measured in `drive`)")
    parser.add_argument("--dogegen-server", default="127.0.0.1:28930", dest="dogegen_server")
    parser.add_argument("--settle", type=float, default=2.5, help="seconds after each frame change (zone ramp + panel)")
    parser.add_argument("--profile", default=None, help="calibration_profile.yaml path")
    parser.add_argument("--no-native", action="store_true", dest="no_native", help="do NOT enter calibration mode / identity MHC (measure the current state knowingly)")
    parser.add_argument("--quick", action="store_true", help="fit: few iterations (smoke)")
    parser.add_argument("--knots", default="auto", choices=("never", "auto", "always"), help="fit: free-form near-field estimate profile")
    parser.add_argument("--k0", type=float, default=None,
                        help="fit: start exponent of the power-law drive curve when the drive sweep is unusable (default 0.55; "
                             "multi-start 0.40 / 0.55 / 0.70; ignored with a usable measured drive curve)")
    from argparse import BooleanOptionalAction
    parser.add_argument("--fade-report", action=BooleanOptionalAction, default=True, dest="fade_report",
                        help="fit: evaluate the candidate pixel-luminance fades on the measured rings (default on; ~45 s per fade)")
    parser.add_argument("--estimate", default="auto", choices=("exp", "knots", "auto"),
                        help="export: which estimate to write (auto = the fit's knots-gate choice)")
    parser.add_argument("--verbose", action="store_true", help="fit: print every iteration")
    parser.add_argument("--name", default=None, help="export: panel short name for the file names")
    parser.add_argument("--out", default=None, help="export: output directory (default results/fald_profile_<name>_<mode>_<date>)")
    parser.add_argument("--keep-geometry", action="store_true", dest="keep_geometry",
                        help="preflight on an existing run: keep its measured geometry (white, gamma, sensor) — for augment / re-verify")
    parser.add_argument("--augment-regime", default="auto", choices=("off", "id", "auto"), dest="augment_regime",
                        help="fit: the augment patterns read layer-OFF, through the awake overlay in identity, or auto "
                             "(default: id when the run's current augment read identity and augment_id.json is complete, else off)")
    parser.add_argument("--lum-fade", default=None, dest="lum_fade",
                        help="export: pixel-luminance fade LO,HI in as-if-white nits (chosen from the fit's fade_report) or "
                             "'keep' (the fit's own); REQUIRED for an SDR (gamma) panel file")
    parser.add_argument("--boost-table", default=None, dest="boost_table",
                        help="fit: the panel's black-frame LED boost table (boost_table.json of the inside probe; 'none' forgets the run's). The model then scales B_true by the step LUT of the frame's non-black zone count")
    parser.add_argument("--extended", action="store_true", help="verify: add 1-nit rings, thin bars and steep ramps to the set")
    parser.add_argument("--bin", default=None, help="verify: read through THIS panel file instead of the exported one (A/B)")
    parser.add_argument("--fit-json", default=None, dest="fit_json", help="verify with --bin: that file's fit result JSON (model columns)")
    parser.add_argument("--decide", action="append", default=[], metavar="KEY=CHOICE[=REASON]",
                        help=f"preflight: answer a seam (repeatable; {SEAM_PANEL_CLASS} / {SEAM_CELL_PITCH} = abort|proceed), "
                             "e.g. --decide 'fald_profile:cell_pitch=proceed=owner accepts the uncovered strip'")
    parser.add_argument("--overwrite", action="store_true",
                        help="export: replace an existing panel file of the same name written by ANOTHER run (default: refused)")
    args = parser.parse_args(argv)
    args.monitor_explicit = monitor_given(argv)
    ctx = _common.resolve_run(args, create=(args.phase == "preflight"))
    args.run = ctx.root
    result = build(args, ctx)
    _common.emit_and_record(ctx, result)
    return 0 if result.status == "ran" else 1


if __name__ == "__main__":
    sys.exit(main())
