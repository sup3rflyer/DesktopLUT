"""Tests for Track 3 deliverables:
- Item 11: Dashboard RUN_HEADER rescore on luminance/white/gamma change, early SDR white header emit,
  and sub-nit-robust median tone_and_tint.
- Item 12: Live build_preview practical summary + probe_iteration + verify handback.
- Item 7: Characterize timed check-in window_evidence + RunLog tally routing + live feed summary.
"""

from __future__ import annotations

import json
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import MagicMock

import pytest

from dlc.checkin import window_evidence
from dlc.dashboard import practical as _practical
from dlc.dashboard.publish import feed_entry
from dlc.dashboard.state import DashboardState
from dlc.events import Ev, Event, EventWriter, RunLog, read_events

REAL_RUNS_ROOT = Path(r"H:\Projects\DesktopLUT\DLC\runs")
REAL_SDR_RUN = REAL_RUNS_ROOT / "20261214_205918_885371_sdr_asus_proart_pa32ucxr" / "events.jsonl"
REAL_HDR_CHAR = REAL_RUNS_ROOT / "20261214_150430_624483_hdr_asus_proart_pa32ucxr" / "events.jsonl"
REAL_SDR_CHAR = REAL_RUNS_ROOT / "20261214_204909_428059_sdr_asus_proart_pa32ucxr" / "events.jsonl"


def _ev(event: str, *, stage: str = "refine-mhc-grayscale", phase: str | None = None,
        t: str = "2026-12-14T21:00:00.000", **data) -> Event:
    return Event(level="INFO", stage=stage, event=event, data=data, time=t,
                 phase=phase if phase is not None else stage)


def _sdr_gray_read(sig: float, Y: float, *, stage: str = "refine-mhc-grayscale",
                   t: str = "2026-12-14T21:00:05.000", role: str = "target",
                   disposition: str | None = None, label: str | None = None) -> Event:
    code = int(round(sig * 1023))
    data = {
        "ok": True, "role": role, "label": label or f"g{code:04d}",
        "rgb": [code, code, code], "signal": [sig, sig, sig],
        "xy": [0.3127, 0.3290], "Y": Y,
    }
    if disposition is not None:
        data["disposition"] = disposition
    return _ev(Ev.PATCH_READ, stage=stage, t=t, **data)


# ---------------------------------------------------------------------------
# Item 11: target_peak rescore & robust dark tone
# ---------------------------------------------------------------------------

def test_run_header_luminance_update_rescores_current_stage() -> None:
    st = DashboardState()
    st.ingest(_ev(Ev.RUN_HEADER, stage="run", phase="run", t="2026-12-14T21:00:00.000",
                  mode="SDR", is_hdr=False, gamma=2.2, luminance=120.0,
                  white={"xy": [0.3127, 0.3290], "cct": 6504}))
    st.ingest(_ev(Ev.STAGE_START, stage="refine-mhc-grayscale", t="2026-12-14T21:00:01.000"))

    achieved = 117.4015
    for i, sig in enumerate((0.15, 0.25, 0.375, 0.5, 0.75, 1.0)):
        st.ingest(_sdr_gray_read(sig, achieved * (sig ** 2.2),
                                 t=f"2026-12-14T21:00:{10 + i:02d}.000"))

    before = st.charts()["practical"]
    assert before["limits"]["target_peak"] == 120.0
    assert before["limits"]["white"]["tY"] == 120.0
    assert before["limits"]["white"]["dY"] < -2.0
    assert before["offset_L"] < -0.25

    # Updated header arrives with the achieved SDR white luminance.
    st.ingest(_ev(Ev.RUN_HEADER, stage="run", phase="refine-mhc-grayscale", t="2026-12-14T21:01:00.000",
                  mode="SDR", is_hdr=False, gamma=2.2, luminance=achieved,
                  white={"xy": [0.3127, 0.3290], "cct": 6504}))

    after = st.charts()["practical"]
    assert after["limits"]["target_peak"] == 117.4
    assert after["limits"]["white"]["tY"] == 117.4
    assert abs(after["limits"]["white"]["dY"]) < 0.05
    assert abs(after["offset_L"]) < 0.05
    assert abs(after["tone"]["dark"]) < 0.05
    assert abs(after["tone"]["light"]) < 0.05
    live_de = st._live_de_summary()["metrics"]["de2000"]
    assert live_de["avg"] < 0.05


def test_run_header_update_does_not_overwrite_earlier_stage() -> None:
    st = DashboardState()
    st.ingest(_ev(Ev.RUN_HEADER, stage="run", phase="run", t="2026-12-14T21:00:00.000",
                  mode="SDR", is_hdr=False, gamma=2.2, luminance=120.0,
                  white={"xy": [0.3127, 0.3290], "cct": 6504}))
    st.ingest(_ev(Ev.STAGE_START, stage="measure:raw", t="2026-12-14T21:00:01.000"))
    st.ingest(_sdr_gray_read(1.0, 120.0, stage="measure:raw", t="2026-12-14T21:00:02.000"))

    # Start refine-mhc-grayscale and emit early luminance header BEFORE refine reads land.
    st.ingest(_ev(Ev.STAGE_START, stage="refine-mhc-grayscale", t="2026-12-14T21:01:00.000"))
    st.ingest(_ev(Ev.RUN_HEADER, stage="run", phase="refine-mhc-grayscale", t="2026-12-14T21:01:01.000",
                  mode="SDR", is_hdr=False, gamma=2.2, luminance=117.4,
                  white={"xy": [0.3127, 0.3290], "cct": 6504}))

    raw_pts = list(st._cie_by_stage["measure:raw"].values())
    assert len(raw_pts) == 1
    assert raw_pts[0]["tY"] == pytest.approx(120.0, abs=0.01)


def test_tone_and_tint_robust_to_sub_nit_quantization_noise() -> None:
    grays = [
        # Sub-nit quantization noise below TONE_Y_FLOOR (0.5 nit): must be excluded.
        {"signal": 0.05, "Y": 0.14, "tY": 0.16, "dY": -13.15, "tw": 0.0, "tm": 0.0},
        {"signal": 0.08, "Y": 0.39, "tY": 0.43, "dY": -9.29, "tw": 0.0, "tm": 0.0},
        # Dark greys >= 0.5 nit with one noisy low-nit point (-3.6%) and clean points around -0.4%.
        {"signal": 0.125, "Y": 1.17, "tY": 1.21, "dY": -3.62, "tw": 0.1, "tm": 0.0},
        {"signal": 0.20, "Y": 3.41, "tY": 3.42, "dY": -0.30, "tw": 0.1, "tm": 0.1},
        {"signal": 0.30, "Y": 8.47, "tY": 8.50, "dY": -0.40, "tw": 0.0, "tm": 0.1},
        {"signal": 0.40, "Y": 15.9, "tY": 16.0, "dY": -0.60, "tw": 0.0, "tm": 0.0},
        {"signal": 0.45, "Y": 20.6, "tY": 20.6, "dY": 0.10, "tw": 0.0, "tm": 0.0},
        # Light greys
        {"signal": 0.60, "Y": 38.2, "tY": 38.1, "dY": 0.25, "tw": 0.0, "tm": 0.0},
        {"signal": 0.80, "Y": 72.1, "tY": 72.0, "dY": 0.15, "tw": 0.0, "tm": 0.0},
        {"signal": 1.00, "Y": 117.8, "tY": 117.4, "dY": 0.34, "tw": 0.0, "tm": 0.0},
    ]
    res = _practical.tone_and_tint(grays, peak=117.8, black=0.015)
    assert res["n_dark"] == 5
    assert res["dark"] == pytest.approx(-0.40, abs=0.01)
    assert res["n_light"] == 3
    assert res["light"] == pytest.approx(0.25, abs=0.01)


def test_header_data_uses_live_sdr_white_nits() -> None:
    from dlc.calibrate import Calibration

    cal = object.__new__(Calibration)
    cal.ctx = SimpleNamespace(root=Path("runs/test_run"))
    cal.display = SimpleNamespace(name="TestMon")
    cal.monitor = 0
    cal.mode = "SDR"
    cal.content_mode = "SDR"
    cal.bit_depth = 10
    cal.calib = {"flow": "full"}
    cal.target_name = "srgb_22_120"
    cal._planned_stages = lambda: []
    cal._spec = lambda: SimpleNamespace(is_hdr=False, gamma=2.2, luminance_nits=120.0, colorspace="sRGB")
    cal._sdr_refined_white_nits = lambda capture=False: None
    cal._correction_store = lambda: (_ for _ in ()).throw(RuntimeError("skip"))
    cal.profile = SimpleNamespace()

    # Before live override: falls back to nominal 120.0.
    assert cal._header_data()["luminance"] == 120.0

    # During refine-mhc-grayscale: live achieved white overrides nominal.
    cal._live_sdr_white_nits = 117.4015
    assert cal._header_data()["luminance"] == 117.4015

    # After cleanup: falls back cleanly.
    cal._live_sdr_white_nits = None
    assert cal._header_data()["luminance"] == 120.0


# ---------------------------------------------------------------------------
# Item 12: Live build_preview end-to-end (practical + probe_iteration)
# ---------------------------------------------------------------------------

def test_build_preview_populates_practical_and_yields_to_verify() -> None:
    st = DashboardState()
    st.ingest(_ev(Ev.RUN_HEADER, stage="run", phase="run", t="2026-12-14T21:00:00.000",
                  mode="SDR", is_hdr=False, gamma=2.2, luminance=117.4,
                  white={"xy": [0.3127, 0.3290], "cct": 6504}))

    # Even when verify content_weights are installed, adaptive build probes must NOT be filtered out.
    st.content_weights = {(1023, 1023, 1023): (0.5, "core")}

    # Settled post-MHC stage (baseline before 3D LUT build).
    st.ingest(_ev(Ev.STAGE_START, stage="measure:post-mhc", t="2026-12-14T21:01:00.000"))
    st.ingest(_sdr_gray_read(1.0, 117.4, stage="measure:post-mhc", t="2026-12-14T21:01:05.000"))
    st.ingest(_sdr_gray_read(0.5, 25.0, stage="measure:post-mhc", t="2026-12-14T21:01:06.000"))

    # Enter build-install-3dlut: emit progress with probe pass iteration + optimizer_iteration + probes.
    st.ingest(_ev(Ev.STAGE_START, stage="build-install-3dlut", t="2026-12-14T21:05:00.000"))
    st.ingest(_ev(Ev.PROGRESS, stage="build-install-3dlut", t="2026-12-14T21:05:10.000",
                  patches_done=10, patches_total=200, iteration=3))
    st.ingest(_ev(Ev.OPTIMIZER_ITER, stage="optimize", phase="build-install-3dlut",
                  t="2026-12-14T21:05:11.000", iteration=1, measured_mean_de=0.6, measured_max_de=2.0))
    for i, (sig, Y) in enumerate(((0.25, 117.4 * (0.25 ** 2.2)),
                                  (0.5, 117.4 * (0.5 ** 2.2)),
                                  (0.75, 117.4 * (0.75 ** 2.2)),
                                  (1.0, 117.4))):
        st.ingest(_sdr_gray_read(sig, Y, stage="build-install-3dlut",
                                 t=f"2026-12-14T21:05:{20 + i:02d}.000",
                                 role="probe", disposition="probe", label=f"pr{i}"))
    # Also add a chromatic probe whose RGB code is NOT in content_weights.
    st.ingest(_ev(Ev.PATCH_READ, stage="build-install-3dlut", t="2026-12-14T21:05:30.000",
                  ok=True, role="probe", disposition="probe", label="pr_red",
                  rgb=[768, 128, 128], signal=[0.75, 0.125, 0.125], xy=[0.55, 0.34], Y=20.0))

    c = st.charts()
    bp = c["build_preview"]
    assert bp["active"] is True
    assert bp["stage"] == "build-install-3dlut"
    assert bp["iterations"] == 1
    assert bp["probe_iteration"] == 3
    assert bp["practical"]["weighting"] == "survey"
    assert bp["practical"]["n"] == 5   # all 5 fresh probes retained despite content_weights
    assert bp["practical"]["score"] is not None
    assert bp["practical"]["content"] is None
    assert bp["practical"]["limits"]["white"]["tY"] == 117.4

    # Verify read lands: build_preview yields automatically back to settled charts.
    st.ingest(_ev(Ev.STAGE_START, stage="measure:verify", t="2026-12-14T21:20:00.000"))
    st.ingest(_sdr_gray_read(1.0, 117.4, stage="measure:verify", t="2026-12-14T21:20:05.000"))
    c2 = st.charts()
    assert c2["stage"] == "measure:verify"
    assert c2["build_preview"]["active"] is False


# ---------------------------------------------------------------------------
# Item 7: characterize timed check-in evidence & RunLog routing
# ---------------------------------------------------------------------------

def test_window_evidence_folds_characterize_events_and_omits_outside(tmp_path: Path) -> None:
    char_log = tmp_path / "char_events.jsonl"
    ew = EventWriter(char_log)
    ew.write("INFO", "characterize", "thermal_block", tier="stream",
             block=1, state="glide", k=1.4, ref_nits=87.4, net=0.006, gross=0.006,
             active_channel="G", op_streak=0, protection_limited=False)
    ew.write("INFO", "characterize", "thermal_block", tier="stream",
             block=2, state="CONVERGED:convergent", k=1.01, ref_nits=87.8, net=0.001, gross=0.002,
             active_channel="G", op_streak=4, protection_limited=False)
    ew.write("INFO", "characterize", "noise_band", nits=0.06, sigma_de=0.0002, reads=20)
    ew.write("INFO", "characterize", "eotf_point", signal=0.5, target_nits=92.0, measured_nits=91.5)
    ew.write("INFO", "characterize", "eotf_sweep", undershoot=-0.02, points=9, clipped=1)
    ew.write("INFO", "characterize", "settle", patch_level="dark", settled=True, settle_seconds=0.0, reads=4)

    ev = window_evidence(char_log, 0)
    ch = ev.get("characterize")
    assert ch is not None
    assert ch["thermal_blocks"] == 2
    assert ch["latest_thermal_block"]["block"] == 2
    assert ch["latest_thermal_block"]["state"] == "CONVERGED:convergent"
    assert ch["noise_bands"] == 1
    assert ch["eotf_points"] == 1
    assert ch["eotf_sweep"] == {"undershoot": -0.02, "points": 9, "clipped": 1}
    assert ch["settle"] == 1
    assert ch["last_event"] == "settle"

    # Feed formatting shows characterize progress clearly.
    fe = feed_entry({"time": "2026-12-14T15:30:00", "level": "INFO", "stage": "characterize",
                     "event": Ev.CHECK_IN, "data": {"seq": 2, "evidence": ev}})
    assert fe["title"] == "check-in #2"
    assert "block 2 CONVERGED" in fe["text"]
    assert "1 noise" in fe["text"]

    # Non-characterize log omits the optional "characterize" key.
    other_log = tmp_path / "other_events.jsonl"
    ew2 = EventWriter(other_log)
    ew2.write("INFO", "measure:verify", "patch_read", ok=True, role="target", dE=0.45, dE_metric="CIEDE2000")
    ev2 = window_evidence(other_log, 0)
    assert "characterize" not in ev2


def test_feed_entry_formats_probe_checkin() -> None:
    fe = feed_entry({"time": "2026-12-14T21:10:00", "level": "INFO", "stage": "build-install-3dlut",
                     "event": Ev.CHECK_IN,
                     "data": {"seq": 4, "evidence": {"reads": 120, "max_dE": None, "warnings": [],
                                                     "probe": {"reads": 120, "max_dE": 1.42}}}})
    assert fe["title"] == "check-in #4"
    assert "probe max 1.42" in fe["text"]
    assert "120 probes" in fe["text"]


def test_stage_characterize_routes_events_through_runlog(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    import dlc.calibrate as cal_mod
    from dlc.dip import DisplayInstrumentProfile

    run_dir = tmp_path / "run_char"
    (run_dir / "measurements").mkdir(parents=True)
    events_path = run_dir / "events.jsonl"
    runlog = RunLog(events_path, phase="characterize")

    cal = object.__new__(cal_mod.Calibration)
    cal.ctx = SimpleNamespace(root=run_dir, events_path=events_path, log=lambda msg: None)
    cal.runlog = runlog
    cal.display = SimpleNamespace(name="TestPanel", temperamental_channel="G")
    cal.mode = "SDR"
    cal.calib = {"display_refresh": 60}
    cal.characterize_config = None
    cal.patch_window_report = {"area_pct": 10.0}
    cal.profile = SimpleNamespace(meter=SimpleNamespace(model="i1DisplayPro"))
    cal.run_date = SimpleNamespace(isoformat=lambda: "2026-12-14")
    cal.liveness = SimpleNamespace(stall_after_s=60.0, set_stall_after=lambda s: None,
                                   activity=lambda st: None, check=lambda st: None,
                                   progress=lambda st: None)
    cal._transfer = lambda: None
    cal._maybe_timed_checkin = lambda st: None
    cal._correction_store = lambda: None
    cal._save = lambda: None
    cal._stage = lambda name, fn: fn()
    cal._characterize_review_seam = lambda outcome, prior_dip: None

    fake_store = MagicMock()
    fake_store.get.return_value = None
    fake_store.path = tmp_path / "dip_store.json"
    cal._dip_store = lambda: fake_store
    monkeypatch.setattr(cal_mod, "active_correction", lambda *a, **kw: None)

    def fake_run_characterization(*, measure, transfer, config, cold_channel, display, events, ndjson_path):
        events.write("INFO", "characterize", "thermal_block", tier="stream", block=1, state="glide")
        events.write("INFO", "characterize", "noise_band", nits=0.5, sigma_de=0.002, reads=20)
        events.write("INFO", "characterize", "eotf_point", signal=1.0, target_nits=120.0, measured_nits=118.0)
        dip = DisplayInstrumentProfile(display=display, mode="SDR")
        return SimpleNamespace(dip=dip, digest={"ok": True}, needs_adjudication=False,
                               question=None, flags=[], ndjson_path=None)

    monkeypatch.setattr(cal_mod, "run_characterization", fake_run_characterization)

    cal.stage_characterize()

    assert runlog.tally["thermal_block"] == 1
    assert runlog.tally["noise_band"] == 1
    assert runlog.tally["eotf_point"] == 1

    written = read_events(events_path)
    by_name = {e.event: e for e in written}
    assert by_name["thermal_block"].phase == "characterize"
    assert by_name["thermal_block"].effective_tier == "stream"
    assert by_name["noise_band"].phase == "characterize"


# ---------------------------------------------------------------------------
# Offline replays against real PA32UCXR run logs (skipped if logs absent)
# ---------------------------------------------------------------------------

@pytest.mark.skipif(not REAL_SDR_RUN.exists(), reason="local real SDR run fixture absent")
def test_replay_real_sdr_item11_and_item12() -> None:
    events = read_events(REAL_SDR_RUN)
    st = DashboardState()
    post_refine = None
    mid_build = None
    for i, ev in enumerate(events):
        st.ingest(ev)
        if i == 1020:
            post_refine = st.charts()
        elif i == 8000:
            mid_build = st.charts()
    final = st.charts()

    assert post_refine is not None
    pr = post_refine["practical"]
    assert pr["limits"]["target_peak"] == pytest.approx(pr["limits"]["white"]["tY"], abs=0.1)
    assert abs(pr["limits"]["white"]["dY"]) < 1.0
    assert abs(pr["tone"]["dark"]) < 1.5
    assert abs(pr["offset_L"]) < 0.1

    assert mid_build is not None
    bp = mid_build["build_preview"]
    assert bp["active"] is True
    assert bp["stage"] == "build-install-3dlut"
    assert bp["iterations"] >= 1
    assert bp["probe_iteration"] is not None and bp["probe_iteration"] >= 1
    assert bp["practical"]["n"] > 100
    assert bp["practical"]["score"] is not None and bp["practical"]["score"] < 1.0

    assert final["stage"] == "measure:verify"
    assert final["build_preview"]["active"] is False


@pytest.mark.skipif(not (REAL_HDR_CHAR.exists() and REAL_SDR_CHAR.exists()),
                    reason="local real characterize run fixtures absent")
def test_replay_real_characterize_item7() -> None:
    hdr_ev = window_evidence(REAL_HDR_CHAR, 0)
    assert hdr_ev["characterize"]["thermal_blocks"] == 122
    assert hdr_ev["characterize"]["noise_bands"] == 4
    assert hdr_ev["characterize"]["eotf_points"] == 9
    assert hdr_ev["characterize"]["settle"] == 2
    assert hdr_ev["characterize"]["eotf_sweep"]["points"] == 9

    sdr_ev = window_evidence(REAL_SDR_CHAR, 0)
    assert sdr_ev["characterize"]["thermal_blocks"] == 4
    assert sdr_ev["characterize"]["noise_bands"] == 4
    assert sdr_ev["characterize"]["eotf_points"] == 9
    assert sdr_ev["characterize"]["settle"] == 2
