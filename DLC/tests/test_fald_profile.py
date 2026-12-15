"""The user-facing FALD profiling flow (dlc.fald.profile + dlc.stages.fald_profile): plans respect the
meter keep-out and the panel's transfer, the synthetic panel + fit recover a hidden truth, and the stage
tool chains under --simulate with seams (one StageResult per phase) and check-in events."""
from __future__ import annotations

import json
from argparse import Namespace

import pytest

pytest.importorskip("scipy")
from dlc.fald import profile as P  # noqa: E402
from dlc.fald.model import FaldParams  # noqa: E402
from dlc.runs import create_run  # noqa: E402
from dlc.stages import fald_profile  # noqa: E402
from dlc.stages import _common  # noqa: E402


def _geo(**kw):
    base = dict(width=1920, height=1080, cols=24, rows=24, diagonal_in=16.0, meter=(975, 555), white_nits=1000.0)
    base.update(kw)
    return P.PanelGeometry.from_diagonal(**base)


# ----------------------------------------------------------------------------- geometry + plans
def test_geometry_from_diagonal_and_codes():
    g = P.PanelGeometry.from_diagonal(3840, 2160, 48, 48, 32.0, meter=(1950, 1110), white_nits=1842.0)
    assert abs(g.px_mm - 0.1845) < 0.001
    assert g.cell_w == 80 and g.cell_h == 45 and g.meter_cell == (24, 24)
    assert g.code(10.0) == 307                      # PQ 10 nits
    assert g.min_gap_h >= 110 and g.min_gap_v >= 185     # past the i1D3 body


def test_sdr_gamma_codes_round_trip():
    g = P.PanelGeometry.from_diagonal(3840, 2160, 48, 48, 32.0, meter=(1950, 1110), transfer="gamma", bit_depth=8,
                                      white_nits=120.0, sdr_gamma=2.2)
    c = g.code(10.0)
    assert 0 < c < 255 and abs(g.nits(c) - 10.0) < 0.5
    assert g.white == (255, 255, 255) and g.nits(255) == 120.0


def test_choose_scale_exact_and_rescaled():
    assert P.choose_scale(3840, 2160, 48, 48) == (5, 3840, 2160)
    s, w, h = P.choose_scale(2560, 1440, 40, 25)          # 64 × 57.6 px cells: no exact factor
    assert (w // s) % 40 == 0 and (h // s) % 25 == 0
    # a rescaled canvas: the meter follows it and px_mm keeps the panel's physical size
    g = P.PanelGeometry.from_diagonal(2560, 1440, 40, 25, 27.0, meter=(1280, 720))
    prm = g.base_params()
    cm = g.canvas_meter(prm)
    assert abs(cm[0] - prm.width / 2) < 1e-6 and abs(cm[1] - prm.height / 2) < 1e-6
    assert abs(prm.px_mm * prm.width - g.px_mm * g.width) < 1e-6


def test_plans_drop_offpanel_patterns_and_preflight_can_count_them():
    g = _geo(meter=(60, 540))                              # sensor 60 px from the left edge
    dropped = P.plan_dropped(g)
    assert dropped.get("leak") and dropped.get("rings")     # every L-side window is off the panel
    for name, fn in P.PLANS.items():
        for p in fn(g):
            assert all(geo[2] > 0 and geo[3] > 0 for _, geo in p.shapes), (name, p.name)


def test_plans_keep_highlights_outside_the_keepout():
    g = _geo()
    mx, my = g.meter
    for name, fn in P.PLANS.items():
        if name == "register":
            continue                                                # sweeps a window edge ACROSS the sensor by design
        for p in fn(g):
            for code, (x, y, cx, cy) in p.shapes[1:]:
                if max(code) < g.code(0.5 * g.white_nits):
                    continue                                        # dim content may sit anywhere
                x0, y0, x1, y1 = x * g.width, y * g.height, (x + cx) * g.width, (y + cy) * g.height
                if x0 <= mx <= x1 and y0 <= my <= y1:
                    assert name == "drive" and (p.group in ("peak", "white", "primaries") or p.name.startswith("DRV:flat")), (name, p.name)
                    continue
                dx = max(x0 - mx, mx - x1, 0.0)
                dy = max(y0 - my, my - y1, 0.0)
                assert dx >= g.min_gap_h - 1 or dy >= g.min_gap_v - 1, (name, p.name, dx, dy)


def test_ratio_patterns_reference_an_aux_pattern():
    g = _geo()
    for name, fn in P.PLANS.items():
        pats = fn(g)
        names = {p.name for p in pats}
        for p in pats:
            if p.kind == "ratio":
                assert p.ref in names and next(q for q in pats if q.name == p.ref).kind == "aux", (name, p.name)


# ----------------------------------------------------------------------------- reads → items
def _synthetic_reads(g, phases=("register", "drive", "leak", "rings", "heldout")):
    panel = P.SyntheticFaldPanel.hidden(g)
    pats, reads = [], {}
    for ph in phases:
        for p in P.PLANS[ph](g):
            pats.append(p)
            reads[p.name] = P.Read(p.name, panel.read(p.shapes, g.meter))
    return panel, pats, reads


def test_items_use_ring_ratios_and_drop_floor_reads():
    g = _geo()
    _, pats, reads = _synthetic_reads(g, ("rings",))
    items = P.build_items(pats, reads, g.meter)
    assert items and all(it["base"] is not None for it in items)
    assert 0.5 < min(it["y"] for it in items) < max(it["y"] for it in items) < 1.6
    groups = {it["group"] for it in items}
    assert {"rings", "rings@fine", "rings@area", "rings@drive", "rings@held"} <= groups


def test_chan_weights_and_flat_sweep_from_drive_reads():
    g = _geo()
    panel, pats, reads = _synthetic_reads(g, ("drive",))
    cw = P.chan_weights_from_reads(reads)
    assert cw is not None and abs(sum(cw) - 1.0) < 1e-9
    assert all(abs(a - b) < 0.02 for a, b in zip(cw, panel.params.chan_weights))
    sweep = P.flat_sweep(g, pats, reads)
    assert len(sweep) >= 8
    top = [r for r in sweep if r["fraction"] == 1.0][0]
    assert abs(top["measured_nits"] / top["expected_nits"] - 1.0) < 0.05


def test_sdr_gamma_fit_recovers_the_exponent():
    g = _geo(transfer="gamma", bit_depth=8, white_nits=120.0, sdr_gamma=2.2)
    panel, pats, reads = _synthetic_reads(g, ("drive",))
    sweep = P.flat_sweep(g, pats, reads)
    gamma = P.fit_sdr_gamma(sweep, reads["DRV:white"].y, g.max_code)
    assert gamma is not None and abs(gamma - 2.2) < 0.1


def test_register_finds_a_shifted_sensor_without_a_kernel():
    g = _geo()
    truth = (g.meter[0] + 11, g.meter[1] - 7)
    panel = P.SyntheticFaldPanel.hidden(g)
    pats = P.plan_register(g)
    reads = {p.name: P.Read(p.name, panel.read(p.shapes, truth)) for p in pats}
    reg = P.register_sensor(g, pats, reads)                         # no kernel involved
    assert reg["ok"], reg
    # the model's aperture is a disc sampled on a 5-px grid and the sweep steps 10 px: the midpoint lands
    # within ~one reduced pixel of the truth (the ProArt's meter self-registration was good to ~7 px)
    assert abs(reg["sensor_px"][0] - truth[0]) <= 8 and abs(reg["sensor_px"][1] - truth[1]) <= 8, reg["sensor_px"]
    assert 60 <= reg["x"]["width_10_90_px"] <= 140            # ≈ the aperture diameter (2 × 55 px)


def test_grid_step_finds_the_boundary():
    g = _geo()
    panel = P.SyntheticFaldPanel.hidden(g)
    pats = P.plan_grid(g)
    reads = {p.name: P.Read(p.name, panel.read(p.shapes, g.meter)) for p in pats}
    a0 = g.base_params().stat_area0_px2                            # the prior (the truth is 1000): ± ~10 px
    for ax, cell in (("x", g.cell_h), ("y", g.cell_w)):
        stp = P.grid_step(pats, reads, ax, a0, cell)
        assert stp["ok"] and stp["contrast"] > 0.02 and abs(stp["offset_px"]) <= 12, stp


def test_predictions_freeze_and_compare():
    g = _geo()
    panel, pats, reads = _synthetic_reads(g, ("heldout",))
    pred = P.predictions(panel.params, pats, g.meter)              # the truth predicts itself
    score = P.compare_predictions(pats, reads, pred)
    assert score and all(v["mean_abs"] < 1.5 for v in score.values()), score


@pytest.mark.slow
def test_the_fit_recovers_the_hidden_estimate():
    g = _geo()
    panel, pats, reads = _synthetic_reads(g)
    dc = P.drive_curve_from_reads(g, pats, reads)
    base = g.base_params(white_nits=reads["DRV:white"].y, chan_weights=P.chan_weights_from_reads(reads),
                         **({"drive_curve": dc} if dc else {}))
    items = P.build_items(pats, reads, g.meter)
    # quick=False: the THOROUGH fit (the flag only sets iteration budgets — max_nfev 40 vs 6, four phase seeds
    # vs two — never what is fitted). The stage tool DEFAULTS to quick=True, and that path recovers this same
    # hidden estimate too: measured 2026-09-21, scale err 0.27 mm / phase 0.86 px / held-out 1.47 against the
    # 4.0 / 12.0 / 2.5 asserted here, in 122 s against 132 s. So this test is not the quick path's gate, and
    # switching it would buy ~8 %, not the budget ratio: the evaluator calls dominate, not the iteration count.
    res = P.run_fit(base, items, quick=False, knots="never", fit_drive_k=not dc, log=lambda *a: None)
    t = panel.params
    b = res["stage_b"]
    assert abs(b["est_scale_mm"] - t.est_scale_mm) < 4.0
    assert abs(b["est_phase_px"] - t.est_phase_px) < 12.0
    assert res["heldout"]["rings@held"]["mean_abs"] < 2.5
    p2 = P.params_from_dict(res["params"])
    assert isinstance(p2, FaldParams) and p2.transfer == "pq"


# ----------------------------------------------------------------------------- the stage tool under --simulate
_DEFAULTS = dict(monitor=1, mode="SDR", simulate=True, pipe="", zones="32x18", diagonal_in=32.0, px_mm=None, meter=None,
                 bit_depth=None, white_nits=1000.0, dogegen_server="127.0.0.1:28930", settle=0.0, profile=None,
                 no_native=False, quick=True, knots="never", verbose=False, name="sim", out=None, bin=None, fit_json=None,
                 keep_geometry=False, augment_regime="off", lum_fade=None, extended=False)


def _ns(ctx, **over):
    return Namespace(**{**_DEFAULTS, "run": ctx.root, **over})


def _run(ctx, phase, **over):
    res = fald_profile.build(_ns(ctx, phase=phase, **over), ctx)
    _common.record_stage(ctx, res)
    return res


def test_stage_preflight_records_geometry_and_enters_native(tmp_path):
    ctx = create_run("SDR", display="sim", run_dir=tmp_path / "run")
    res = _run(ctx, "preflight")
    assert res.status == "ran", res.as_dict()
    assert res.metrics["width"] == 2560 and res.metrics["cols"] == 32 and res.metrics["cell_px"] == [80.0, 80.0]
    st = _common.load_dlc_state(ctx)
    assert st["fald"]["geometry"]["transfer"] == "gamma" and st["fald"]["geometry"]["bit_depth"] == 8
    assert "entered calibration mode" in " ".join(res.actions_taken)


def test_stage_preflight_tells_when_a_previous_run_left_calibration_mode_on(tmp_path):
    """The profiling flow enters calibration mode too, and a ~40-minute pass is the one most likely to be
    interrupted — so it needs enter-neutral's stale-session tell (shared: stages/_common)."""
    ctx = create_run("SDR", display="sim", run_dir=tmp_path / "run")
    first = _run(ctx, "preflight")
    assert first.metrics["stale_calibration_mode"] is False
    assert first.metrics["snapshot_retained"] is False
    assert first.metrics["entered_calibration"] is True
    assert "stale_calibration_mode" not in [a.code for a in first.anomalies]

    second = _run(ctx, "preflight")        # the crashed-pass-then-rerun corner
    assert second.metrics["stale_calibration_mode"] is True
    assert second.metrics["snapshot_retained"] is True
    assert second.metrics["stale_session_mismatch"] == []
    stale = [a for a in second.anomalies if a.code == "stale_calibration_mode"]
    assert len(stale) == 1 and stale[0].severity == "low"


def test_stage_restore_does_not_claim_a_stack_it_did_not_restore(tmp_path):
    """phase_restore reported "user stack restored" because calibration.exit RETURNED, never from its `restored`
    flag — so a pass whose DesktopLUT had nothing to put back read as a clean finish. The user's whole FALD
    configuration (panel file, pedestal mode, temporal, starfield) comes back through that snapshot and no
    other way, because the flow only ever switches the layer off."""
    ctx = create_run("SDR", display="sim", run_dir=tmp_path / "run")
    assert _run(ctx, "preflight").status == "ran"
    good = _run(ctx, "restore")
    assert good.status == "ran"
    assert good.metrics["stack_restored"] is True
    assert "stack_not_restored" not in [a.code for a in good.anomalies]
    assert good.advice["default_policy_verdict"] == "done"

    # DesktopLUT restarted mid-pass: its in-memory captures are gone, so the exit restores nothing — and must say so.
    ctx2 = create_run("SDR", display="sim", run_dir=tmp_path / "run2")
    assert _run(ctx2, "preflight").status == "ran"
    (ctx2.root / _common.SIM_STATE_FILE).unlink()
    bad = _run(ctx2, "restore")
    assert bad.metrics["stack_restored"] is False
    lost = [a for a in bad.anomalies if a.code == "stack_not_restored"]
    assert len(lost) == 1 and lost[0].severity == "high" and "restored NOTHING" in lost[0].detail
    assert bad.advice["default_policy_verdict"] == "judge_restore"
    assert bad.advice["overridden_verdict"] == "done"


def test_stage_restore_without_a_session_raises_no_false_alarm(tmp_path):
    """--no-native never enters calibration mode, so there is no capture to restore: calling
    exit(restore_snapshot=True) anyway read restored:false on a fixed server and raised a FALSE high
    `stack_not_restored` (and on a pre-fix server it could restore an EARLIER run's stale snapshot). The same holds
    for a second restore after the first already left calibration mode."""
    ctx = create_run("SDR", display="sim", run_dir=tmp_path / "run")
    pre = _run(ctx, "preflight", no_native=True)
    assert pre.status == "ran", pre.as_dict()
    assert pre.metrics["entered_calibration"] is False
    res = _run(ctx, "restore", no_native=True)
    assert res.status == "ran"
    assert "calibration_exit" not in res.raw                       # never asked DesktopLUT to restore anything
    assert res.metrics["stack_restored"] is None
    assert not [a for a in res.anomalies if a.severity == "high"]
    assert res.advice["default_policy_verdict"] == "done"

    ctx2 = create_run("SDR", display="sim", run_dir=tmp_path / "run2")
    assert _run(ctx2, "preflight").status == "ran"
    assert _run(ctx2, "restore").metrics["stack_restored"] is True
    again = _run(ctx2, "restore")
    assert "calibration_exit" not in again.raw and not [a for a in again.anomalies if a.severity == "high"]


def test_stage_restore_still_exits_after_an_enter_that_failed_client_side(tmp_path, monkeypatch):
    """A client-side enter failure (the pipe timeout — the spec says the request may still be APPLIED server-side)
    cannot prove DesktopLUT did not enter: the run records `entered` as unknown and restore still exits."""
    from dlc.controller import CalibrationController

    ctx = create_run("SDR", display="sim", run_dir=tmp_path / "run")
    real_enter = CalibrationController.enter_neutral

    def enter_then_time_out(self, *a, **k):
        real_enter(self, *a, **k)                    # landed server-side...
        raise TimeoutError("pipe timed out")         # ...but the client never heard back

    monkeypatch.setattr(CalibrationController, "enter_neutral", enter_then_time_out)
    pre = _run(ctx, "preflight")
    assert pre.status == "failed" and pre.metrics["entered_calibration"] is False
    assert _common.load_dlc_state(ctx)["fald"]["entered"] is None
    monkeypatch.setattr(CalibrationController, "enter_neutral", real_enter)
    res = _run(ctx, "restore")
    assert "calibration_exit" in res.raw and res.metrics["stack_restored"] is True


def test_stage_refuses_measuring_before_preflight(tmp_path):
    ctx = create_run("SDR", display="sim", run_dir=tmp_path / "run")
    res = _run(ctx, "rings")
    assert res.status == "blocked" and res.anomalies[0].code == "no_preflight" and ":" not in res.stage


def test_stage_preflight_rejects_bad_zones(tmp_path):
    ctx = create_run("SDR", display="sim", run_dir=tmp_path / "run")
    res = _run(ctx, "preflight", zones="2304")
    assert res.status == "blocked" and res.anomalies[0].code == "zones_arg"


def test_stage_measuring_phases_emit_checkins_and_honour_cancel(tmp_path):
    ctx = create_run("SDR", display="sim", run_dir=tmp_path / "run")
    assert _run(ctx, "preflight").status == "ran"
    reg = _run(ctx, "register")
    assert reg.status == "ran", reg.as_dict()
    assert reg.preconditions["transport_ok"] and "sensor_px" in reg.metrics
    events = [json.loads(l) for l in ctx.events_path.read_text(encoding="utf-8").splitlines() if l.strip()]
    cis = [e for e in events if e["event"] == "check_in" and e["stage"] == "fald-profile"]
    assert cis and cis[0]["phase"] == "register" and "reads" in cis[0]["data"] and cis[0]["tier"] == "digest"
    (ctx.root / "control.json").write_text(json.dumps({"action": "cancel"}), encoding="utf-8")
    rings = _run(ctx, "rings")
    assert rings.status == "failed" and rings.anomalies[0].code == "cancelled"


def test_acm_off_is_graded_by_the_pipe_build():
    """C8 (2026-09-14): a build that reads ACM through DisplayConfig (color_mode_source present) and still says
    SDR means ACM is really off -> high; an older build (no color_mode_source) cannot see ACM -> advisory."""
    new_off = fald_profile.acm_off_anomaly("SDR", {"color_space": "SDR", "color_mode_source": "displayconfig2"})
    assert new_off and new_off[0] == "acm_off" and new_off[2] == "high"
    old = fald_profile.acm_off_anomaly("SDR", {"color_space": "SDR"})
    assert old and old[0] == "acm_off" and old[2] == "medium" and "false positive" in old[1]
    assert fald_profile.acm_off_anomaly("SDR", {"color_space": "ACM_SDR", "color_mode_source": "displayconfig2"}) is None
    assert fald_profile.acm_off_anomaly("HDR", {"color_space": "SDR", "color_mode_source": "dxgi"}) is None
    assert fald_profile.acm_off_anomaly("SDR", {"color_space": "HDR"}) is None     # mode_mismatch handles that


@pytest.mark.slow
def test_stage_chain_sdr_to_export_and_verify(tmp_path):
    ctx = create_run("SDR", display="sim", run_dir=tmp_path / "run")
    for ph in ("preflight", "register", "grid", "drive", "leak", "rings"):
        res = _run(ctx, ph)
        assert res.status == "ran", (ph, res.as_dict())
    fit = _run(ctx, "fit")
    assert fit.status == "ran", fit.as_dict()
    assert fit.metrics["stage_b"]["est_scale_mm"] > 0 and "rings@held" in fit.metrics["heldout"]
    held = _run(ctx, "heldout")
    assert held.status == "ran" and (ctx.root / "fald" / "heldout_predictions.json").exists()
    exp = _run(ctx, "export", out=str(tmp_path / "export"), lum_fade="keep")      # SDR export requires a fade choice
    assert exp.status == "ran" and exp.metrics["format"] == "FLD3" and (tmp_path / "export" / "sim_sdr_fald_panel.bin").exists()
    assert exp.metrics["transfer"] == "gamma" and any("FLD3" in n for n in exp.notes)
    ver = _run(ctx, "verify")                       # the mock accepts mode SDR since the 2026-09-14 port (work guide P7)
    assert ver.status == "ran", ver.as_dict()
    assert "scorecard" in ver.metrics and ver.raw["set_fald_params"]["transfer"] == "gamma"
    assert _run(ctx, "restore").status == "ran"


def test_augment_plan_ramps_use_their_flat_as_model_base():
    g = _geo()
    pats = P.plan_augment(g)
    groups = {p.group for p in pats}
    assert {"rings@low", "rings@lowheld", "halo", "halo@held", "ramp"} <= groups
    ramps = [p for p in pats if p.group == "ramp" and p.kind == "ratio"]
    assert len(ramps) == 4 and all("base_code" in p.meta for p in ramps)
    panel = P.SyntheticFaldPanel.hidden(g)
    reads = {p.name: P.Read(p.name, panel.read(p.shapes, g.meter)) for p in pats}
    items = P.build_items(pats, reads, g.meter)
    for it in items:
        if it["group"] == "ramp":
            bc = it["base"][0][0][0]
            assert it["base"] == [((bc, bc, bc), P.FULL)]
        assert it.get("level") is not None
    # the truth model reproduces its own ratios, level report carries every grey
    rep = P.level_report(P.Evaluator(panel.params), items)
    # the hidden panel's LEDs are off below 0.5 nit: that level can drop out at the read floor, the others must be there
    assert {1.0, 2.0} <= {r["nits"] for r in rep if r["group"] == "rings@low"}


def test_stage_augment_reads_off_and_identity_interleaved(tmp_path):
    ctx = create_run("SDR", display="sim", run_dir=tmp_path / "run")
    assert _run(ctx, "preflight").status == "ran"
    st = _common.load_dlc_state(ctx)
    res = _run(ctx, "augment")                                  # no exported file yet: OFF only
    assert res.status == "ran", res.as_dict()
    assert res.metrics["states"] == ["off"]
    raw = json.loads((ctx.root / "fald" / "augment.json").read_text(encoding="utf-8"))
    assert raw["complete"] and raw["meter"] == st["fald"]["geometry"]["meter"]
    assert "halo" in res.metrics["groups"] and "ramp" in res.metrics["groups"]


def test_extended_verify_set_refs_resolve():
    g = _geo()
    pats = P.plan_verify_extended(g)
    names = {p.name for p in pats}
    assert {"VX:BAR2:L120", "VX:LOW1:R120", "VX:RAMP:hdown"} <= names
    for p in pats:
        if p.kind == "ratio":
            assert p.ref in names


def test_stage_restore_passes_the_preflight_stale_tell(tmp_path, monkeypatch):
    """On a server predating the snapshot store, an earlier session left open on this monitor means its one
    restore slot holds the CLEARED state — so phase_restore must hand the preflight's stale-session tell to
    the restore gate (it downgrades a "restored" answer to incomplete), not restore blind."""
    ctx = create_run("SDR", display="sim", run_dir=tmp_path / "run")
    assert _run(ctx, "preflight").status == "ran"
    assert _run(ctx, "preflight").metrics["stale_calibration_mode"] is True      # re-entered over a stale session
    tell = _common.load_dlc_state(ctx)["fald"]["stale_tell"]
    assert isinstance(tell, dict) and tell.get("stale_pairs")
    seen = {}
    real = _common.request_snapshot_restore

    def spy(controller, **kw):
        seen.update(kw)
        return real(controller, **kw)

    monkeypatch.setattr(_common, "request_snapshot_restore", spy)
    _run(ctx, "restore")
    assert seen.get("stale_tell") == tell



# ----------------------------------------------------------------------------- preflight seams: panel class + cell pitch
def test_panel_class_concern_matrix():
    c = fald_profile.panel_class_concern
    assert c("mini-LED IPS", 2304) is None              # the PA32UCXR
    assert c("mini-LED IPS", None) is None              # the synthetic rehearsal display (tech names mini-LED)
    assert c("VA", 384) is None and c("IPS FALD", None) is None and c("edge-lit local dimming", None) is None
    assert c("QD-OLED", None) == "oled" and c("WOLED", None) == "oled" and c("OLED", 100) == "oled"
    assert c("IPS", None) == "no_local_dimming" and c("IPS", 0) == "no_local_dimming"
    assert c(None, None) == "no_local_dimming"
    # a stated panel.emission IS the class, whatever the tech string and the zone count seem to say
    assert c("mini-LED IPS", 2304, "backlight_global") == "no_local_dimming"     # dimming off / not zone-dimmed
    assert c("IPS", None, "backlight_local") is None and c(None, None, "backlight-local") is None
    assert c("mini-LED IPS", 2304, "oled") == "oled" and c("IPS", None, "OLED") == "oled"
    assert c("WOLED", None, "backlight_local") is None                           # the owner's word
    assert c("mini-LED IPS", 2304, None) is None and c("IPS", None, "") == "no_local_dimming"   # unstated: as before


def test_preflight_panel_class_seam_honours_the_profiles_stated_emission(tmp_path, monkeypatch):
    from dataclasses import replace as _replace
    from dlc import calibration_profile as cp

    def profile(emission, *, tech="mini-LED IPS", zones=2304):
        base = cp.Profile.synthetic(monitor=1)
        disp = _replace(base.displays[0], name="Test panel",
                        panel=cp.PanelInfo(tech=tech, backlight_zones=zones, emission=emission))
        prof = _replace(base, displays=(disp,))
        monkeypatch.setattr(cp, "load_profile", lambda path=None: prof)
        return "test_profile.yaml"

    # a mini-LED the profile states as a global backlight: the seam, with the stated class as evidence
    ctx = create_run("SDR", display="sim", run_dir=tmp_path / "global")
    res = _run(ctx, "preflight", profile=profile("backlight_global"))
    assert res.status == "blocked" and res.anomalies[0].code == "panel_class", res.as_dict()
    seam = res.raw["seam"]
    assert seam["digest"]["concern"] == "no_local_dimming" and "panel.emission 'backlight_global'" in seam["question"]
    assert seam["digest"]["evidence"] == {"monitor": 1, "display": "Test panel", "tech": "mini-LED IPS",
                                          "backlight_zones": 2304, "emission": "backlight_global"}
    assert _nothing_entered(ctx)
    # an OLED by statement, on a tech string that does not say so
    ctx = create_run("SDR", display="sim", run_dir=tmp_path / "oled")
    res = _run(ctx, "preflight", profile=profile("oled", tech="Some panel", zones=None))
    assert res.status == "blocked" and res.raw["seam"]["digest"]["concern"] == "oled" and _nothing_entered(ctx)
    # a panel stated zone-dimmed passes the class gate although its tech names no local dimming
    ctx = create_run("SDR", display="sim", run_dir=tmp_path / "local")
    res = _run(ctx, "preflight", profile=profile("backlight_local", tech="IPS", zones=None))
    assert not any(a.code.startswith("panel_class") for a in res.anomalies), res.as_dict()
    assert fald_profile.SEAM_PANEL_CLASS not in (res.raw.get("seams") or {}) and "seam" not in res.raw


def _profile_with_panel(monkeypatch, *, tech, zones, monitor=1):
    """--profile under --simulate: the stage reads THIS profile's display (load_profile monkeypatched)."""
    from dataclasses import replace as _replace
    from dlc import calibration_profile as cp
    base = cp.Profile.synthetic(monitor=monitor)
    disp = _replace(base.displays[0], name="Test panel", panel=cp.PanelInfo(tech=tech, backlight_zones=zones))
    prof = _replace(base, displays=(disp,))
    monkeypatch.setattr(cp, "load_profile", lambda path=None: prof)
    return "test_profile.yaml"


def _nothing_entered(ctx):
    st = _common.load_dlc_state(ctx)
    return "geometry" not in st["fald"] and not st["fald"].get("entered")


@pytest.mark.parametrize("tech,zones,concern", [("WOLED", None, "oled"), ("IPS", None, "no_local_dimming")])
def test_preflight_panel_class_seam_before_anything_is_entered(tmp_path, monkeypatch, tech, zones, concern):
    ctx = create_run("SDR", display="sim", run_dir=tmp_path / "run")
    prof = _profile_with_panel(monkeypatch, tech=tech, zones=zones)
    res = _run(ctx, "preflight", profile=prof)
    assert res.status == "blocked" and res.anomalies[0].code == "panel_class", res.as_dict()
    seam = res.raw["seam"]
    assert seam["key"] == fald_profile.SEAM_PANEL_CLASS and seam["options"] == ["abort", "proceed"]
    assert seam["recommendation"] == "abort" and seam["digest"]["concern"] == concern
    assert seam["digest"]["evidence"] == {"monitor": 1, "display": "Test panel", "tech": tech, "backlight_zones": zones}
    assert repr(tech) in seam["question"] and res.advice["default_policy_verdict"] == "judge_panel_class"
    assert _nothing_entered(ctx) and "calibration_enter" not in res.raw
    # abort: still nothing entered
    ab = _run(ctx, "preflight", profile=prof, decide=["fald_profile:panel_class=abort=owner says no"])
    assert ab.status == "blocked" and ab.anomalies[0].code == "panel_class_aborted" and _nothing_entered(ctx)
    # an off-vocabulary choice keeps the seam open
    odd = _run(ctx, "preflight", profile=prof, decide=["fald_profile:panel_class=yes"])
    assert odd.status == "blocked" and odd.anomalies[0].code == "panel_class"
    # proceed: the flow runs, the decision is in the run record
    go = _run(ctx, "preflight", profile=prof, decide=["fald_profile:panel_class=proceed=owner knows the panel"])
    assert go.status == "ran", go.as_dict()
    rec = _common.load_dlc_state(ctx)["fald"]["decisions"][fald_profile.SEAM_PANEL_CLASS]
    assert rec["choice"] == "proceed" and rec["reason"] == "owner knows the panel" and rec["by"] == "--decide"
    # a --keep-geometry re-entry on the same panel replays the recorded decision
    again = _run(ctx, "preflight", profile=prof, keep_geometry=True)
    assert again.status == "ran" and any("run record" in a for a in again.actions_taken)


def test_preflight_panel_class_passes_a_zone_dimmed_panel_silently(tmp_path, monkeypatch):
    ctx = create_run("SDR", display="sim", run_dir=tmp_path / "run")
    res = _run(ctx, "preflight", profile=_profile_with_panel(monkeypatch, tech="mini-LED IPS", zones=2304))
    assert res.status == "ran" and "seam" not in res.raw and "seams" not in res.raw
    assert not [a for a in res.anomalies if a.code.startswith("panel_class")]


def test_preflight_simulate_without_profile_is_the_synthetic_mini_led(tmp_path):
    ctx = create_run("SDR", display="sim", run_dir=tmp_path / "run")
    res = _run(ctx, "preflight")
    assert res.status == "ran" and "seam" not in res.raw and "decisions" not in _common.load_dlc_state(ctx)["fald"]


def test_preflight_unknown_display_is_a_panel_class_seam(tmp_path, monkeypatch):
    ctx = create_run("SDR", display="sim", run_dir=tmp_path / "run")
    prof = _profile_with_panel(monkeypatch, tech="mini-LED IPS", zones=2304, monitor=7)    # nothing on monitor 1
    res = _run(ctx, "preflight", profile=prof)
    assert res.status == "blocked" and res.raw["seam"]["digest"]["concern"] == "unknown_panel"
    assert _nothing_entered(ctx)


def test_preflight_exact_pitch_is_silent_pa_frame(tmp_path):
    ctx = create_run("SDR", display="sim", run_dir=tmp_path / "run")
    res = _run(ctx, "preflight", monitor=0, zones="48x48")              # simulated monitor 0 = 3840x2160 (PA32UCXR grid)
    assert res.status == "ran", res.as_dict()
    assert res.metrics["cell_px"] == [80.0, 45.0] and "lattice" not in res.metrics and "seam" not in res.raw
    assert not {"cell_not_integer", "cell_pitch", "lattice_refused"} & {a.code for a in res.anomalies}


def test_preflight_refuses_a_lattice_the_loader_would_refuse(tmp_path):
    ctx = create_run("SDR", display="sim", run_dir=tmp_path / "run")
    res = _run(ctx, "preflight", zones="600x24")                         # more zones per axis than the loader holds (512)
    assert res.status == "blocked" and res.anomalies[0].code == "lattice_refused"
    assert "600x24" in res.anomalies[0].detail and "512" in res.anomalies[0].detail
    assert res.metrics["lattice"]["fits"] is False and _nothing_entered(ctx)
    # mechanical: no seam a decision could answer
    again = _run(ctx, "preflight", zones="600x24", decide=["fald_profile:cell_pitch=proceed"])
    assert again.status == "blocked" and again.anomalies[0].code == "lattice_refused"


def test_preflight_fractional_pitch_runs_at_native_resolution(tmp_path):
    """The most common mini-LED monitor (27-inch 2560x1440, 1152 zones = 48x24, 53.33 x 60 px) used to be refused (a
    2640-px rounded lattice) and 36x18 / 30x18 were cell-pitch seams (uncovered strip + drift). Since fractional zone pitch
    (docs/fald-fractional-pitch.md) the panel file's lattice is the frame: no seam, a note, the lattice in the metrics."""
    ctx = create_run("SDR", display="sim", run_dir=tmp_path / "run")
    for zones, pitch, zone_w in (("48x24", 2560 / 48, [53, 54]), ("36x18", 2560 / 36, [71, 72]), ("30x18", 2560 / 30, [85, 86])):
        res = _run(ctx, "preflight", zones=zones)                        # simulated monitor 1 = 2560x1440
        assert res.status == "ran", res.as_dict()
        assert "seam" not in res.raw and not {"cell_pitch", "lattice_refused"} & {a.code for a in res.anomalies}
        lat = res.metrics["lattice"]
        assert lat["fits"] and lat["exact"] and lat["fractional"] and lat["lattice_px"] == [2560, 1440]
        assert lat["uncovered_px"] == [0, 0] and lat["max_drift_cells"] == [0.0, 0.0]
        assert lat["pitch_px"][0] == pytest.approx(pitch, abs=1e-4) and lat["zone_px"][0] == zone_w
        assert lat["header_cell_px"] == [0, 0] and lat["extent_word"] == 2560 | (1440 << 16)
        assert any("fractional zone pitch" in n for n in res.notes)
        assert _common.load_dlc_state(ctx)["fald"]["geometry"]["cols"] == int(zones.split("x")[0])


def test_preflight_rejects_a_malformed_decide(tmp_path):
    ctx = create_run("SDR", display="sim", run_dir=tmp_path / "run")
    res = _run(ctx, "preflight", decide=["fald_profile:cell_pitch"])
    assert res.status == "blocked" and res.anomalies[0].code == "decide_arg"


# ----------------------------------------------------------------------------- the DWM-hook render path (2026-12-15)
class _HookCtl:
    """The real mock controller seen through a DesktopLUT that renders through the DWM hook: state.get says
    ``overlay.dwm_hook_mode`` True with the overlay ASLEEP whatever the FALD layer does (the layer runs inside the hook),
    plus the hook's own report — the panel file status (``hook.fald_panels``), the governor and ``fald_refusal``."""

    def __init__(self, panel_status="applied", governor="running", refusal="none", report=True):
        from dlc.controller import CalibrationController
        self.inner = CalibrationController.mock()
        self.panel_status, self.governor, self.refusal, self.report = panel_status, governor, refusal, report

    def call(self, method, params=None):
        out = self.inner.call(method, params)
        if method != "state.get":
            return out
        out = json.loads(json.dumps(out))
        out.setdefault("overlay", {}).update({"awake": False, "dwm_hook_mode": True})
        hook = out.setdefault("hook", {})
        hook["active"] = True
        if self.report:
            hook["fald_panels"] = [{"left": 3840, "top": 0, "mode": "SDR", "status": self.panel_status}]
        for key, layer in (out.get("layers") or {}).items():
            if self.report:
                layer["fald_core_governor"] = {"state": self.governor if layer.get("fald") else "unknown"}
            else:
                layer.pop("fald_core_governor", None)
            layer["fald_refusal"] = self.refusal
        return out

    def set_layers(self, monitor, mode, **layers):
        return self.inner.set_layers(monitor, mode, **layers)

    def query_monitors(self):
        return self.inner.query_monitors()


class _TrackerS:
    def __init__(self, controller):
        self.controller = controller
        vc = fald_profile.VirtualClock()
        self.sleep, self.now = vc.sleep, vc.now


def _sdr_panel_file(tmp_path):
    from dlc.fald.export import export_panel_params
    path = tmp_path / "sdr_panel.bin"
    export_panel_params(_small_model(transfer="gamma", sdr_gamma=2.2, white_nits=200.0), path)
    return str(path)


def _tracker_cycle(ctl, tmp_path, monitor=1):
    from dlc.stage import StageResult
    inner = getattr(ctl, "inner", ctl)
    inner.call("runtime.set_fald_params", {"monitor": monitor, "mode": "SDR", "params_path": _sdr_panel_file(tmp_path)})
    tr = fald_profile.OverlayTracker(_TrackerS(ctl), monitor, "SDR")
    waits = [tr.set(st) for st in ("off", "id", "on", "off")]
    res = StageResult("t")
    tr.report(res, "rings")
    return tr, waits, res


def test_hook_renders_needs_the_hook_and_the_overlay_saying_hook_mode():
    assert fald_profile.hook_renders({"hook": {"active": True}, "overlay": {"dwm_hook_mode": True}})
    # hook mode even while mid-re-injection (hook.active False): wait_hook_fald reports hook-not-active cleanly
    assert fald_profile.hook_renders({"hook": {"active": False}, "overlay": {"dwm_hook_mode": True}})
    # the mock / an older build: hook.active alone (or no dwm_hook_mode report) is the overlay path
    assert not fald_profile.hook_renders({"hook": {"active": True}, "overlay": {"dwm_hook_mode": False}})
    assert not fald_profile.hook_renders({"hook": {"active": True}, "overlay": {}})
    assert not fald_profile.hook_renders(None)


def test_overlay_tracker_in_hook_mode_raises_no_false_overlay_never_woke(tmp_path):
    """In DWM-hook mode the overlay sleeps with the FALD layer on (the layer runs in the hook): the tracker must judge
    the layer by the hook's own report, not call every identity / ON read an overlay that never woke."""
    tr, waits, res = _tracker_cycle(_HookCtl(), tmp_path)
    assert tr.hook_mode and tr.hook_pos == (3840, 0)                 # simulated monitor 1 sits right of the 3840-px primary
    assert all(w["ok"] is True and w["path"] == "hook" for w in waits), waits
    assert not res.anomalies, [(a.code, a.detail) for a in res.anomalies]
    assert res.metrics["render_path"] == "hook" and res.metrics["off_overlay"] == "hook"
    assert tr.file_meta()["render_path"] == "hook"


@pytest.mark.parametrize("bad", [dict(panel_status="build_failed"), dict(panel_status="refused"),
                                 dict(refusal="shaders_not_ready"), dict(governor="unknown")])
def test_overlay_tracker_in_hook_mode_flags_a_layer_the_hook_does_not_run(bad, tmp_path):
    tr, waits, res = _tracker_cycle(_HookCtl(**bad), tmp_path)
    assert [w["ok"] for w in waits] == [True, False, False, True]
    codes = [(a.code, a.severity) for a in res.anomalies]
    assert codes == [("fald_hook_not_running", "high")], codes
    assert "overlay_never_woke" not in {a.code for a in res.anomalies}


def test_overlay_tracker_in_hook_mode_on_a_build_without_the_hook_report_is_a_note(tmp_path):
    tr, waits, res = _tracker_cycle(_HookCtl(report=False), tmp_path)
    assert [w["ok"] for w in waits] == [True, None, None, True]
    assert not res.anomalies and any("unverifiable" in n for n in res.notes)


def test_overlay_tracker_off_the_hook_keeps_the_overlay_rule(tmp_path):
    """The mock reports dwm_hook_mode False: the overlay path, its wait and its anomalies, unchanged."""
    from dlc.controller import CalibrationController
    tr, waits, res = _tracker_cycle(CalibrationController.mock(), tmp_path)
    assert not tr.hook_mode and res.metrics["render_path"] == "overlay"
    assert all(w.get("path") != "hook" for w in waits)
    assert [w["ok"] for w in waits] == [True, True, True, True]           # the overlay sleeps OFF, wakes identity / ON
    assert not res.anomalies and res.metrics["off_overlay"] == "asleep"


def test_preflight_has_no_stale_hook_anomaly(tmp_path):
    ctx = create_run("SDR", display="sim", run_dir=tmp_path / "run")
    res = _run(ctx, "preflight")
    assert res.status == "ran" and "hook_active" not in {a.code for a in res.anomalies}
    assert res.metrics["render_path"] in ("overlay", "hook")
    assert _common.load_dlc_state(ctx)["fald"]["render_path"] == res.metrics["render_path"]


# ----------------------------------------------------------------------------- --monitor across phases
def test_monitor_given_reads_the_command_line():
    assert fald_profile.monitor_given(["--phase", "fit", "--monitor", "0"])
    assert fald_profile.monitor_given(["--monitor=2"])
    assert not fald_profile.monitor_given(["--phase", "fit"])
    assert not fald_profile.monitor_given(["--monitors", "1"])


def test_later_phases_follow_the_preflight_monitor(tmp_path):
    """A run profiled on monitor 1: a later phase called without --monitor (argparse default 0) runs on monitor 1, an
    explicit --monitor that disagrees is refused, an explicit one that agrees runs."""
    ctx = create_run("SDR", display="sim", run_dir=tmp_path / "run")
    assert _run(ctx, "preflight", monitor=1).status == "ran"
    assert _common.load_dlc_state(ctx)["fald"]["monitor"] == 1
    ns = _ns(ctx, phase="aid", monitor=0, monitor_explicit=False)        # the CLI default, --monitor not given
    res = fald_profile.build(ns, ctx)
    assert res.status == "ran", res.as_dict()
    assert ns.monitor == 1 and res.metrics["monitor"] == 1
    assert any("monitor 1" in n for n in res.notes)
    bad = fald_profile.build(_ns(ctx, phase="aid", monitor=0, monitor_explicit=True), ctx)
    assert bad.status == "blocked" and bad.anomalies[0].code == "monitor_mismatch"
    ok = fald_profile.build(_ns(ctx, phase="aid", monitor=1, monitor_explicit=True), ctx)
    assert ok.status == "ran" and ok.metrics["monitor"] == 1
    # a programmatic caller (no monitor_explicit): its args.monitor is its choice
    prog = fald_profile.build(_ns(ctx, phase="aid", monitor=0), ctx)
    assert prog.status == "blocked" and prog.anomalies[0].code == "monitor_mismatch"


# ----------------------------------------------------------------------------- strict panel read + export self-check
def _small_model(**over):
    from dlc.fald.model import FaldModel
    base = dict(est_phase_px=-18.0, est_phase_py=-24.5, est_aniso=0.85, est_support_cells=5, kernel_pnorm=1.75,
                core_mm=10.8, tail_mm=32.4, tail_frac=0.45)
    base.update(over)
    return FaldModel(FaldParams(**base))


def _patch_f32(path, offset, value):
    import struct
    b = bytearray(path.read_bytes())
    b[offset:offset + 4] = struct.pack("<f", value)
    path.write_bytes(bytes(b))


def test_export_self_check_and_strict_read(tmp_path):
    from dlc.fald.export import export_panel_params
    from dlc.fald.panelfile import read_panel_file
    p = tmp_path / "panel.bin"
    info = export_panel_params(_small_model(), p)
    assert info["self_check"] == "strict_runtime"
    assert not (tmp_path / "panel.bin.tmp").exists()
    assert read_panel_file(p, strict_runtime=True)["file_bytes"] == p.stat().st_size
    # a NaN in the drive curve (the first table, right after the header): the C++ refuses it, the lenient read does not
    bad = tmp_path / "nan_curve.bin"
    bad.write_bytes(p.read_bytes())
    _patch_f32(bad, info["header_bytes"], float("nan"))
    read_panel_file(bad)
    with pytest.raises(ValueError, match="non-finite value in curve table"):
        read_panel_file(bad, strict_runtime=True)
    # a non-finite header word the old reader let through (est_phase_px = float word 11)
    hdr = tmp_path / "nan_phase.bin"
    hdr.write_bytes(p.read_bytes())
    _patch_f32(hdr, 52 + 4 * 11, float("inf"))
    read_panel_file(hdr)
    with pytest.raises(ValueError, match="implausible header"):
        read_panel_file(hdr, strict_runtime=True)


def test_strict_read_accepts_fld5_and_refuses_bad_stat_words(tmp_path):
    """FLD5 (P10 ctxpow) is a runtime format since 2026-12-15 (shared/fald_panel.cpp + FaldCtxDrive): the export reads it
    back with the C++ refusals, and the strict reader refuses exactly what ParseFaldPanelParams refuses in words 42-47."""
    import struct
    import numpy as np
    from dlc.fald.export import export_panel_params
    from dlc.fald.panelfile import read_panel_file
    p = tmp_path / "p10.bin"
    for compat in (True, False):                                           # the argument no longer gates FLD5
        info = export_panel_params(_small_model(stat_kind="ctxpow"), p, require_runtime_compat=compat)
        assert info["format"] == "FLD5" and info["self_check"] == "strict_runtime"
    o = read_panel_file(p, strict_runtime=True)
    assert o["magic"] == "FLD5" and o["statKind"] == 1 and o["file_bytes"] == p.stat().st_size
    assert np.float32(o["ctxEps"]) == np.float32(0.05) and np.float32(o["ctxM0"]) == np.float32(1.9645)

    def patched(name, word, value, fmt="<f"):
        q = tmp_path / name
        b = bytearray(p.read_bytes())
        b[4 * word: 4 * word + 4] = struct.pack(fmt, value)
        q.write_bytes(bytes(b))
        return q
    for name, word, value, fmt, why in (
            ("kind0.bin", 42, 0, "<I", "unknown zone statistic"), ("kind2.bin", 42, 2, "<I", "unknown zone statistic"),
            ("eps.bin", 46, 5e-5, "<f", "implausible context-statistic words"),
            ("eps_nan.bin", 46, float("nan"), "<f", "implausible context-statistic words"),
            ("glit.bin", 44, 1.5, "<f", "implausible context-statistic words"),
            ("floor.bin", 45, -0.1, "<f", "implausible context-statistic words"),
            ("m0_nan.bin", 43, float("nan"), "<f", "implausible context-statistic words"),
            ("m0_inf.bin", 43, float("inf"), "<f", "implausible context-statistic words"),
            ("w47.bin", 47, 1, "<I", "implausible context-statistic words")):
        q = patched(name, word, value, fmt)
        for strict in (True, False):
            with pytest.raises(ValueError, match=why):
                read_panel_file(q, strict_runtime=strict)


def test_export_refuses_a_non_finite_value_and_writes_nothing(tmp_path):
    from dlc.fald.export import export_panel_params
    p = tmp_path / "panel.bin"
    with pytest.raises(ValueError, match="est_phase_px"):
        export_panel_params(_small_model(est_phase_px=float("nan")), p)
    assert not p.exists() and not (tmp_path / "panel.bin.tmp").exists()
    # an existing good file is left as it was
    export_panel_params(_small_model(), p)
    before = p.read_bytes()
    with pytest.raises(ValueError):
        export_panel_params(_small_model(est_phase_py=float("inf")), p)
    assert p.read_bytes() == before


def test_export_paths_and_overwrite_rule(tmp_path):
    from dlc.paths import PROJECT_DIR
    d = fald_profile.export_out_dir(None, "pa", "HDR")
    assert d.parent == PROJECT_DIR / "results" and d.name.startswith("fald_profile_pa_HDR_")
    assert fald_profile.export_out_dir("results/x", "pa", "HDR") == PROJECT_DIR / "results" / "x"
    assert fald_profile.export_out_dir(str(tmp_path / "y"), "pa", "HDR") == tmp_path / "y"
    f = tmp_path / "a_HDR_fald_panel.bin"
    assert fald_profile.export_overwrite_refusal(f, None, False) is None             # nothing there yet
    f.write_bytes(b"x")
    assert "--overwrite" in fald_profile.export_overwrite_refusal(f, None, False)    # another run's file
    assert "--overwrite" in fald_profile.export_overwrite_refusal(f, str(tmp_path / "other.bin"), False)
    assert fald_profile.export_overwrite_refusal(f, str(f), False) is None           # this run's own file
    assert fald_profile.export_overwrite_refusal(f, None, True) is None
