"""Where a run's time went, read from the run's own record.

``python -m dlc.run_timing <run folder>`` prints, per stage, the minutes each cause took (first
reads and repeat reads by luminance band, drift references, re-measures after a drift, preheat
blocks that inject heat and blocks that hold the load, re-warms, waits at a seam), and what two
read-policy rules cost in that run:

* **the dark read floor off the neutral axis**: second reads of dark near-neutral patches that are
  not greys. The floor exists to estimate a level's chromaticity spread, and that estimate is kept
  for grey levels only (``<ti3>.noise.json``), so off the axis the extra read fed nothing.
* **the luminance-jump settle**: the extra dwell a presentation carries after a sharp drop, against
  the dwell a characterize run proved clean for the panel.

Nothing here measures or changes anything: it is arithmetic on ``events.jsonl`` and the sessions'
``measurements/*.ndjson``. Time between two events is charged to the later one (what the run was
waiting for); heartbeats are skipped.
"""

from __future__ import annotations

import argparse
import json
from datetime import datetime
from pathlib import Path
from typing import Any, Iterable, Optional, Sequence

__all__ = ["load_jsonl", "profile_events", "preheat_summaries", "session_policy_cost", "run_report",
           "format_report", "main", "LUMINANCE_BANDS", "JUMP_CLEAN_DWELL_S"]

# (upper bound in nits, name). A read's band is the luminance it returned.
LUMINANCE_BANDS: tuple[tuple[float, str], ...] = (
    (0.1, "under 0.1 nit"), (1.0, "0.1 to 1 nit"), (10.0, "1 to 10 nits"),
    (100.0, "10 to 100 nits"), (float("inf"), "100 nits and up"))

# The extra dwell a sharp drop keeps when the panel's dark step was measured clean: the 0.5 s a
# characterize run presents at, less the 0.2 s floor a characterized run presents at (calibrate.main).
JUMP_CLEAN_DWELL_S = 0.3


def load_jsonl(path: Path) -> list[dict[str, Any]]:
    """Every JSON object of a ``.jsonl`` / ``.ndjson`` file, in order; unreadable lines are skipped."""
    out: list[dict[str, Any]] = []
    try:
        text = Path(path).read_text(encoding="utf-8")
    except OSError:
        return out
    for line in text.splitlines():
        line = line.strip()
        if not line:
            continue
        try:
            rec = json.loads(line)
        except ValueError:
            continue
        if isinstance(rec, dict):
            out.append(rec)
    return out


def _seconds(stamp: Any) -> Optional[float]:
    try:
        return datetime.fromisoformat(str(stamp)).timestamp()
    except (TypeError, ValueError):
        return None


def _band(nits: Any) -> str:
    try:
        y = float(nits)
    except (TypeError, ValueError):
        return "no reading"
    for top, name in LUMINANCE_BANDS:
        if y < top:
            return name
    return LUMINANCE_BANDS[-1][1]


def _cause(event: dict[str, Any]) -> tuple[str, Optional[str]]:
    """``(cause, luminance band or None)`` of one event."""
    kind, stage = event.get("event"), event.get("stage")
    data = event.get("data") or {}
    if kind == "patch_read":
        role, disposition = data.get("role"), data.get("disposition")
        band = _band(data.get("Y"))
        if role == "warmup":
            return "warm-up reads", None
        if role == "neutral_ref":
            return "drift reference reads", None
        if role == "probe" or disposition == "probe":
            return "probe reads", band
        if disposition == "appended":
            return "re-measure after a drift", band
        if int(data.get("read_index") or 0) > 0 or disposition == "immediate":
            return "repeat reads", band
        return "first reads", band
    if kind == "progress" and stage == "preheat":
        try:
            soaking = float(data.get("k") or 1.0) > 1.0 + 1e-6
        except (TypeError, ValueError):
            soaking = False
        return ("preheat blocks injecting heat" if soaking else "preheat blocks holding the load"), None
    if kind == "progress" and stage == "rewarm":
        return "re-warm blocks after a drift", None
    if kind == "progress":
        return "bookkeeping", None
    return "other", None


def profile_events(events: Sequence[dict[str, Any]]) -> dict[str, Any]:
    """Minutes per stage and per cause. ``{"total_minutes", "stages": [{"stage", "minutes", "causes":
    [{"cause", "band", "minutes", "count"}]}], "causes": {cause: minutes}, "dark_read_minutes"}``:
    stages in the order they first appear, causes largest first; ``dark_read_minutes`` is every read
    that returned under 1 nit."""
    stages: dict[str, dict[tuple[str, Optional[str]], list[float]]] = {}
    order: list[str] = []
    prev_t: Optional[float] = None
    first_t: Optional[float] = None
    last_t: Optional[float] = None
    waiting_at_seam = False
    for ev in events:
        if ev.get("event") == "heartbeat":
            continue
        t = _seconds(ev.get("time"))
        if t is None:
            continue
        first_t = t if first_t is None else first_t
        last_t = t
        dt = max(0.0, t - prev_t) if prev_t is not None else 0.0
        prev_t = t
        stage = str(ev.get("phase") or ev.get("stage") or "run")
        cause = ("wait at a seam", None) if waiting_at_seam else _cause(ev)
        if stage not in stages:
            stages[stage] = {}
            order.append(stage)
        slot = stages[stage].setdefault(cause, [0.0, 0])
        slot[0] += dt
        slot[1] += 1
        data = ev.get("data") or {}
        waiting_at_seam = ev.get("event") == "seam" and data.get("status") == "paused"
    out_stages = []
    by_cause: dict[str, float] = {}
    dark = 0.0
    dark_bands = {LUMINANCE_BANDS[0][1], LUMINANCE_BANDS[1][1]}
    for stage in order:
        causes = [{"cause": c, "band": b, "minutes": round(v[0] / 60.0, 3), "count": int(v[1])}
                  for (c, b), v in stages[stage].items()]
        causes.sort(key=lambda row: -row["minutes"])
        for (c, b), v in stages[stage].items():
            by_cause[c] = by_cause.get(c, 0.0) + v[0] / 60.0
            if b in dark_bands:
                dark += v[0] / 60.0
        out_stages.append({"stage": stage, "minutes": round(sum(r["minutes"] for r in causes), 2),
                           "causes": causes})
    total = (last_t - first_t) / 60.0 if (first_t is not None and last_t is not None) else 0.0
    return {"total_minutes": round(total, 2), "stages": out_stages,
            "causes": {c: round(m, 2) for c, m in sorted(by_cause.items(), key=lambda kv: -kv[1])},
            "dark_read_minutes": round(dark, 2)}


def preheat_summaries(events: Sequence[dict[str, Any]]) -> list[dict[str, Any]]:
    """One row per preheat / re-warm: its stage, blocks, minutes and how many times heat was injected
    (``soaks`` = the times the load scale went UP from one block to the next, with the first block
    of each; a scale gliding back down is one soak, a scale raised again on the way down is another)."""
    rows: list[dict[str, Any]] = []
    current: Optional[dict[str, Any]] = None
    prev_t: Optional[float] = None
    for ev in events:
        if ev.get("event") == "heartbeat":
            continue
        t = _seconds(ev.get("time"))
        if t is None:
            continue
        dt = max(0.0, t - prev_t) if prev_t is not None else 0.0
        prev_t = t
        if ev.get("event") != "progress" or ev.get("stage") not in ("preheat", "rewarm"):
            continue
        data = ev.get("data") or {}
        stage = str(ev.get("phase") or "run")
        block = data.get("block")
        fresh = (current is None or current["stage"] != stage or current["kind"] != ev.get("stage")
                 or (isinstance(block, int) and block <= current["blocks"] and block <= 1))
        if fresh:
            current = {"stage": stage, "kind": ev.get("stage"), "blocks": 0, "minutes": 0.0,
                       "soaks": 0, "soak_blocks": [], "_k": 1.0}
            rows.append(current)
        try:
            k = float(data.get("k") or 1.0)
        except (TypeError, ValueError):
            k = 1.0
        if k > current["_k"] + 1e-6:
            current["soaks"] += 1
            current["soak_blocks"].append(block)
        current["_k"] = k
        current["blocks"] = int(block) if isinstance(block, int) else current["blocks"] + 1
        current["minutes"] += dt / 60.0
    for row in rows:
        row.pop("_k", None)
        row["minutes"] = round(row["minutes"], 2)
    return rows


def _on_neutral_axis(signal: Any) -> bool:
    try:
        return abs(signal[0] - signal[1]) < 1e-6 and abs(signal[1] - signal[2]) < 1e-6
    except (TypeError, IndexError):
        return False


def session_policy_cost(rows: Iterable[dict[str, Any]], *, jump_clean_s: float = JUMP_CLEAN_DWELL_S,
                        dark_step_residual_nits: Optional[float] = None, jump_clean_rel: float = 0.02
                        ) -> dict[str, Any]:
    """What two read-policy rules cost in one recorded session (the rows of its ``.ndjson``).

    ``dark_floor_off_axis``  the reads after the first in every round the dark floor's early stop
                             ended (``stop == "dark_agree"``) on a patch that is not a grey, with
                             the time each took (the gap to the row before it).
    ``dark_floor_on_axis``   the same on greys: reads the floor is for, kept.
    ``jump_settle``          presentations that carried the jump dwell, the seconds recorded, and
                             the seconds over ``jump_clean_s`` on those the clean dwell would cover.
                             With ``dark_step_residual_nits`` (the panel's measured dark step,
                             ``DisplayInstrumentProfile.dark_step_residual_nits``) that is the
                             presentations whose read came back at ``residual / jump_clean_rel``
                             nits or more, the loop's own rule; without it, all of them (an upper
                             bound).
    """
    rows = list(rows)
    took: dict[Any, float] = {}
    prev_t: Optional[float] = None
    jumps, jump_s, jump_over, covered = 0, 0.0, 0.0, 0
    for rec in rows:
        t = _seconds(rec.get("t"))
        if t is None:
            continue
        if rec.get("seq") is not None and prev_t is not None:
            took[rec["seq"]] = max(0.0, t - prev_t)
        prev_t = t
        bump = rec.get("jump_settle_s")
        if bump:
            jumps += 1
            jump_s += float(bump)
            clean = dark_step_residual_nits is None
            if not clean:
                try:
                    clean = dark_step_residual_nits <= jump_clean_rel * float(rec.get("nits"))
                except (TypeError, ValueError):
                    clean = False
            if clean:
                covered += 1
                jump_over += max(0.0, float(bump) - jump_clean_s)
    off = {"rounds": 0, "reads": 0, "seconds": 0.0}
    on = {"rounds": 0, "reads": 0, "seconds": 0.0}
    for rec in rows:
        if rec.get("role") != "measurement_round" or rec.get("stop") != "dark_agree":
            continue
        extra = list(rec.get("read_seqs") or [])[1:]
        slot = on if _on_neutral_axis(rec.get("signal")) else off
        slot["rounds"] += 1
        slot["reads"] += len(extra)
        slot["seconds"] += sum(took.get(seq, 0.0) for seq in extra)

    def _minutes(slot: dict[str, Any]) -> dict[str, Any]:
        return {"rounds": slot["rounds"], "reads": slot["reads"], "minutes": round(slot["seconds"] / 60.0, 2)}

    return {"dark_floor_off_axis": _minutes(off), "dark_floor_on_axis": _minutes(on),
            "jump_settle": {"presentations": jumps, "minutes": round(jump_s / 60.0, 2),
                            "covered_by_clean_dwell": covered,
                            "minutes_over_clean_dwell": round(jump_over / 60.0, 2),
                            "clean_dwell_s": jump_clean_s}}


def run_report(run_dir: Path, *, jump_clean_s: float = JUMP_CLEAN_DWELL_S,
               dark_step_residual_nits: Optional[float] = None) -> dict[str, Any]:
    """The whole report for a run folder: the event profile, the preheats, and the policy cost per
    session (``measurements/*.ndjson``, characterize and probe logs included when present)."""
    run_dir = Path(run_dir)
    events = load_jsonl(run_dir / "events.jsonl")
    report: dict[str, Any] = {"run": run_dir.name, "profile": profile_events(events),
                              "preheats": preheat_summaries(events), "sessions": {}}
    meas = run_dir / "measurements"
    totals = {"dark_floor_off_axis_minutes": 0.0, "jump_settle_minutes_over_clean_dwell": 0.0}
    if meas.is_dir():
        for nd in sorted(meas.glob("*.ndjson")):
            cost = session_policy_cost(load_jsonl(nd), jump_clean_s=jump_clean_s,
                                       dark_step_residual_nits=dark_step_residual_nits)
            if cost["dark_floor_off_axis"]["rounds"] or cost["dark_floor_on_axis"]["rounds"] \
                    or cost["jump_settle"]["presentations"]:
                report["sessions"][nd.stem] = cost
            totals["dark_floor_off_axis_minutes"] += cost["dark_floor_off_axis"]["minutes"]
            totals["jump_settle_minutes_over_clean_dwell"] += cost["jump_settle"]["minutes_over_clean_dwell"]
    report["policy_cost"] = {k: round(v, 2) for k, v in totals.items()}
    return report


def format_report(report: dict[str, Any], *, min_minutes: float = 0.1) -> str:
    """The report as plain text (causes under ``min_minutes`` are left out of the stage tables)."""
    prof = report["profile"]
    lines = [f"{report['run']}: {prof['total_minutes']:.1f} min "
             f"({prof['dark_read_minutes']:.1f} min in reads under 1 nit)"]
    for stage in prof["stages"]:
        if stage["minutes"] < min_minutes:
            continue
        lines.append(f"\n{stage['stage']}: {stage['minutes']:.1f} min")
        for row in stage["causes"]:
            if row["minutes"] < min_minutes:
                continue
            what = row["cause"] + (f", {row['band']}" if row["band"] else "")
            each = row["minutes"] * 60.0 / row["count"] if row["count"] else 0.0
            lines.append(f"  {row['minutes']:7.2f} min  {row['count']:5d} x {each:6.2f} s  {what}")
    if report["preheats"]:
        lines.append("\npreheats and re-warms:")
        for row in report["preheats"]:
            soaks = (f", heat injected {row['soaks']} time(s) at block(s) "
                     f"{', '.join(str(b) for b in row['soak_blocks'])}" if row["soaks"] else "")
            lines.append(f"  {row['stage']} ({row['kind']}): {row['blocks']} blocks, "
                         f"{row['minutes']:.2f} min{soaks}")
    if report["sessions"]:
        lines.append("\nread policy, per session:")
        for name, cost in report["sessions"].items():
            off, on, jump = cost["dark_floor_off_axis"], cost["dark_floor_on_axis"], cost["jump_settle"]
            lines.append(f"  {name}: dark second reads off the neutral axis {off['reads']} "
                         f"({off['minutes']:.1f} min), on it {on['reads']} ({on['minutes']:.1f} min); "
                         f"jump dwell on {jump['presentations']} presentations ({jump['minutes']:.1f} min; "
                         f"{jump['covered_by_clean_dwell']} of them {jump['minutes_over_clean_dwell']:.1f} min "
                         f"over a {jump['clean_dwell_s']} s dwell)")
        cost = report["policy_cost"]
        lines.append(f"  whole run: {cost['dark_floor_off_axis_minutes']:.1f} min of dark second reads "
                     f"off the neutral axis, {cost['jump_settle_minutes_over_clean_dwell']:.1f} min of "
                     "jump dwell over the clean dwell")
    return "\n".join(lines)


def main(argv: Optional[Sequence[str]] = None) -> int:
    parser = argparse.ArgumentParser(prog="python -m dlc.run_timing",
                                     description="Where a recorded run's time went (offline).")
    parser.add_argument("run_dir", type=Path, help="a run folder (holds events.jsonl)")
    parser.add_argument("--json", action="store_true", help="print the report as JSON")
    parser.add_argument("--jump-clean-s", type=float, default=JUMP_CLEAN_DWELL_S,
                        help="the dwell a sharp drop keeps when the dark step was measured clean")
    parser.add_argument("--dark-step-residual-nits", type=float, default=None,
                        help="the panel's measured dark step (DIP settle_first_read: |rel_y| x to_nits); "
                             "without it every jump dwell counts as shortenable")
    args = parser.parse_args(argv)
    if not (args.run_dir / "events.jsonl").is_file():
        print(json.dumps({"error": f"no events.jsonl in {args.run_dir}"}))
        return 2
    report = run_report(args.run_dir, jump_clean_s=args.jump_clean_s,
                        dark_step_residual_nits=args.dark_step_residual_nits)
    print(json.dumps(report, indent=2) if args.json else format_report(report))
    return 0


if __name__ == "__main__":  # pragma: no cover
    raise SystemExit(main())
