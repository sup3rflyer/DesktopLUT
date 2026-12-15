"""dlc.run_timing: where a recorded run's time went, and what two read-policy rules cost in it."""

from __future__ import annotations

import json
from datetime import datetime, timedelta
from pathlib import Path

import pytest

from dlc import run_timing
from dlc.run_timing import (JUMP_CLEAN_DWELL_S, format_report, load_jsonl, preheat_summaries, profile_events,
                            run_report, session_policy_cost)

T0 = datetime(2026, 12, 14, 15, 0, 0)


def _at(seconds: float) -> str:
    return (T0 + timedelta(seconds=seconds)).isoformat(timespec="milliseconds")


def _read(t, *, phase="measure:raw", role="measurement", y=50.0, read_index=0, disposition=None):
    return {"event": "patch_read", "stage": "measure", "phase": phase, "time": _at(t),
            "data": {"role": role, "Y": y, "read_index": read_index, "disposition": disposition}}


def _block(t, *, phase, block, k, stage="preheat"):
    return {"event": "progress", "stage": stage, "phase": phase, "time": _at(t), "data": {"block": block, "k": k}}


def _events():
    return [
        {"event": "stage_start", "stage": "measure:raw", "time": _at(0)},
        _read(1, role="warmup"),
        _block(31, phase="measure:raw", block=1, k=1.0),
        _block(61, phase="measure:raw", block=2, k=1.6),
        _block(91, phase="measure:raw", block=3, k=1.3),
        _block(121, phase="measure:raw", block=4, k=1.6),             # raised again on the way down
        _block(151, phase="measure:raw", block=5, k=1.0),
        {"event": "heartbeat", "stage": "measure", "time": _at(152)},  # never charged, never a gap
        _read(153, y=120.0),
        _read(161, y=0.05),
        _read(169, y=0.05, read_index=1, disposition="immediate"),
        _read(170, role="neutral_ref", y=88.0, disposition="drift_ref"),
        _block(200, phase="measure:raw", block=1, k=1.0, stage="rewarm"),
        _read(204, y=4.0, disposition="appended"),
        {"event": "seam", "stage": "measure:raw", "time": _at(205), "data": {"status": "paused"}},
        {"event": "stage_start", "stage": "build", "time": _at(805)},   # ten minutes at the seam
        _read(807, phase="build", role="probe", y=0.5, disposition="probe"),
    ]


def test_time_is_charged_to_what_the_run_waited_for():
    prof = profile_events(_events())
    assert prof["total_minutes"] == pytest.approx(807 / 60, abs=0.01)
    stages = {s["stage"]: s for s in prof["stages"]}
    assert list(stages) == ["measure:raw", "build"]                  # in the order they first appear
    raw = {(c["cause"], c["band"]): c for c in stages["measure:raw"]["causes"]}
    assert raw[("preheat blocks injecting heat", None)]["minutes"] == pytest.approx(1.5)
    assert raw[("preheat blocks holding the load", None)]["minutes"] == pytest.approx(1.0)
    assert raw[("first reads", "100 nits and up")]["count"] == 1
    assert raw[("first reads", "under 0.1 nit")]["minutes"] == pytest.approx(8 / 60, abs=1e-3)
    assert raw[("repeat reads", "under 0.1 nit")]["minutes"] == pytest.approx(8 / 60, abs=1e-3)
    assert raw[("drift reference reads", None)]["count"] == 1
    assert raw[("re-warm blocks after a drift", None)]["minutes"] == pytest.approx(0.5)
    assert raw[("re-measure after a drift", "1 to 10 nits")]["count"] == 1
    build = {(c["cause"], c["band"]): c for c in stages["build"]["causes"]}
    assert build[("wait at a seam", None)]["minutes"] == pytest.approx(10.0)
    assert build[("probe reads", "0.1 to 1 nit")]["count"] == 1
    # every read that returned under 1 nit, whatever it was for
    assert prof["dark_read_minutes"] == pytest.approx((8 + 8 + 2) / 60, abs=0.01)
    assert prof["causes"]["wait at a seam"] == pytest.approx(10.0)
    assert sum(s["minutes"] for s in prof["stages"]) == pytest.approx(prof["total_minutes"], abs=0.05)


def test_preheats_count_each_time_the_scale_goes_up():
    rows = preheat_summaries(_events())
    assert [(r["stage"], r["kind"], r["blocks"]) for r in rows] == [("measure:raw", "preheat", 5),
                                                                   ("measure:raw", "rewarm", 1)]
    assert rows[0]["soaks"] == 2 and rows[0]["soak_blocks"] == [2, 4]
    assert rows[0]["minutes"] == pytest.approx(2.5)
    assert rows[1]["soaks"] == 0


def _session_rows():
    def read(seq, t, signal, **extra):
        return {"t": _at(t), "seq": seq, "role": "measurement", "signal": list(signal), "xyz": [1, 1, 1], **extra}

    def round_(t, signal, seqs, stop):
        return {"t": _at(t), "role": "measurement_round", "signal": list(signal), "read_seqs": seqs, "stop": stop}

    grey, tube, bright = (0.1, 0.1, 0.1), (0.12, 0.1, 0.1), (0.8, 0.8, 0.8)
    return [
        read(0, 1.0, bright),
        round_(1.0, bright, [0], "converged"),
        read(1, 9.0, grey, jump_settle_s=1.0, nits=0.06),   # a sharp drop: 1 s of dwell before a 7 s read
        read(2, 16.0, grey),
        round_(16.0, grey, [1, 2], "dark_agree"),       # on the axis: the floor's own job
        read(3, 23.0, tube),
        read(4, 30.5, tube),
        round_(30.5, tube, [3, 4], "dark_agree"),       # off it: the second read fed nothing
        read(5, 38.0, tube),
        read(6, 45.0, tube),
        read(7, 52.0, tube),
        round_(52.0, tube, [5, 6, 7], "converged"),     # a round the DIP sized is not the floor's
        {"t": _at(53.0), "role": "warmup_complete"},
        read(8, 60.0, tube, jump_settle_s=1.0, nits=0.02),
    ]


def test_the_policy_cost_of_one_session():
    cost = session_policy_cost(_session_rows())
    assert cost["dark_floor_off_axis"] == {"rounds": 1, "reads": 1, "minutes": pytest.approx(7.5 / 60, abs=0.01)}
    assert cost["dark_floor_on_axis"] == {"rounds": 1, "reads": 1, "minutes": pytest.approx(7.0 / 60, abs=0.01)}
    jump = cost["jump_settle"]
    assert jump["presentations"] == 2 and jump["minutes"] == pytest.approx(2 / 60, abs=0.01)
    assert jump["clean_dwell_s"] == JUMP_CLEAN_DWELL_S and jump["covered_by_clean_dwell"] == 2
    assert jump["minutes_over_clean_dwell"] == pytest.approx(2 * 0.7 / 60, abs=0.006)
    assert session_policy_cost(_session_rows(), jump_clean_s=1.0)["jump_settle"]["minutes_over_clean_dwell"] == 0.0
    # With the panel's measured dark step, only presentations the loop's own rule would shorten count:
    # a residue of 0.001 nit is 2 % of 0.05 nit, so the 0.06-nit patch is covered and the 0.02-nit one is not.
    measured = session_policy_cost(_session_rows(), dark_step_residual_nits=0.001)["jump_settle"]
    assert measured["presentations"] == 2 and measured["covered_by_clean_dwell"] == 1
    assert session_policy_cost([]) == session_policy_cost([{"role": "measurement_round"}])


def _write_run(root: Path) -> Path:
    run = root / "20261214_hdr_run"
    (run / "measurements").mkdir(parents=True)
    (run / "events.jsonl").write_text("\n".join(json.dumps(e) for e in _events()) + "\nnot json\n\n", "utf-8")
    (run / "measurements" / "post_mhc.ndjson").write_text(
        "\n".join(json.dumps(r) for r in _session_rows()), "utf-8")
    (run / "measurements" / "empty.ndjson").write_text("", "utf-8")
    return run


def test_the_report_of_a_run_folder(tmp_path, capsys):
    run = _write_run(tmp_path)
    assert len(load_jsonl(run / "events.jsonl")) == len(_events())      # the junk line is skipped
    assert load_jsonl(run / "absent.jsonl") == []
    report = run_report(run)
    assert list(report["sessions"]) == ["post_mhc"]                    # a session with nothing to say is left out
    assert report["policy_cost"]["dark_floor_off_axis_minutes"] == pytest.approx(0.12, abs=0.011)
    text = format_report(report)
    assert "measure:raw" in text and "wait at a seam" in text
    assert "heat injected 2 time(s) at block(s) 2, 4" in text
    assert "dark second reads off the neutral axis 1" in text
    json.dumps(report)                                                  # the report is plain data

    assert run_timing.main([str(run)]) == 0
    assert "20261214_hdr_run" in capsys.readouterr().out
    assert run_timing.main([str(run), "--json"]) == 0
    assert json.loads(capsys.readouterr().out)["run"] == "20261214_hdr_run"
    assert run_timing.main([str(tmp_path / "no_such_run")]) == 2
    assert "no events.jsonl" in capsys.readouterr().out
