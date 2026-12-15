"""The FALD profiling flow on panels other than the PA32UCXR (Wave 3-B): pitch-scaled plans / boxes / priors, the zone
grid as a required input, --express, --inherit (an SDR run on an HDR run's panel geometry), the identity panel file,
the fit's hygiene (time-interpolated drift, noise weights, diagnostics, the 2-D phase multistart, knot smoothing by
CV) and a resumable verify — all under --simulate / the synthetic panel."""
from __future__ import annotations

import json
import math
from argparse import Namespace
from dataclasses import replace

import numpy as np
import pytest

from dlc.fald import profile as P
from dlc.runs import create_run
from dlc.stages import _common, fald_profile

# the zoo: a 65" 16x9 TV, a 43" 32x18 4K, the PA32UCXR class (48x48 32"), a dense 96x54 32" (fractional 40-px zones)
ZOO = {
    "tv16x9": dict(width=3840, height=2160, cols=16, rows=9, diagonal_in=65.0),
    "4k32x18": dict(width=3840, height=2160, cols=32, rows=18, diagonal_in=43.0),
    "pa48x48": dict(width=3840, height=2160, cols=48, rows=48, diagonal_in=32.0),
    "dense96x54": dict(width=3840, height=2160, cols=96, rows=54, diagonal_in=32.0),
}


def _zoo(key, **kw):
    z = dict(ZOO[key])
    w, h = z["width"], z["height"]
    return P.PanelGeometry.from_diagonal(meter=(w // 2 - 30, h // 2 + 30), white_nits=1000.0, **{**z, **kw})


def _pa32(**kw):
    return P.PanelGeometry.from_diagonal(width=3840, height=2160, cols=48, rows=48, diagonal_in=32.0, meter=(1947, 1114),
                                         white_nits=1845.9, **kw)


def _synthetic_items(g, phases=("drive", "leak", "rings", "heldout"), *, express=False, truth=None):
    panel = truth or P.SyntheticFaldPanel.hidden(g)
    cm = g.canvas_meter(panel.params)
    pats, reads = [], {}
    for n in phases:
        ps = P.make_plan(n, g, express=express)
        pats += ps
        reads.update({p.name: P.Read(p.name, panel.read(p.shapes, cm)) for p in ps})
    dc = P.drive_curve_from_reads(g, pats, reads)
    base = g.base_params(white_nits=reads["DRV:white"].y, chan_weights=P.chan_weights_from_reads(reads),
                         **({"drive_curve": dc} if dc else {}))
    return panel, base, P.build_items(pats, reads, cm), dc


# ----------------------------------------------------------------------------- pitch-scaled plans, boxes, priors
def test_the_pa32_is_the_identity_of_every_scale():
    g = _pa32()
    assert P.zone_scale(g) == P.area_scale(g) == P.pixel_scale(g) == 1.0
    assert all(v == 1.0 for v in P.fit_scale(g.base_params()).values())
    x0, lo, hi = P.stage_a_box(g.base_params())
    assert x0 == P.STAGE_A_X0 and lo == P.STAGE_A_LO and hi == P.STAGE_A_HI
    assert P.phase_box(g.base_params()) == (P.PHASE_X_BOUND_PX, P.PHASE_Y_BOUND_PX)
    b = g.base_params()
    assert b.aperture_px == pytest.approx(60.0) and b.stat_area0_px2 == pytest.approx(P.STAGE_A_X0["stat_area0_px2"])
    assert P.register_sweep(g) == (P.REG_SPAN_PX, P.REG_STEP_PX)


@pytest.mark.parametrize("key", sorted(ZOO))
def test_zoo_plans_are_valid_and_follow_the_zone(key):
    g = _zoo(key)
    assert P.plan_dropped(g) == {} and P.plan_dropped(g, express=True) == {}, "a central meter loses no pattern"
    for name in P.PLANS:
        for express in (False, True):
            pats = P.make_plan(name, g, express=express)
            names = [p.name for p in pats]
            assert pats and len(names) == len(set(names)), (name, express)
            for p in pats:
                if p.kind == "ratio":
                    assert p.ref in names, (name, p.name, p.ref)
    # the reference window and every ring gap are in zones, never inside the meter body's keep-out
    rings = [p for p in P.make_plan("rings", g) if p.kind == "ratio" and "gap" in p.meta and p.group == "rings"]
    assert rings and all(p.meta["gap"] >= (g.min_gap_h if p.meta["side"] in "RL" else g.min_gap_v) for p in rings)
    # A0: the start inside its geometry-scaled box, the hidden truth too — never clamped at a PA32 bound
    base = g.base_params()
    x0, lo, hi = P.stage_a_box(base)
    truth = P.SyntheticFaldPanel.hidden(g).params
    for n in ("stat_area0_px2", "core_mm", "tail_mm", "aperture_px"):
        assert lo[n] < x0[n] < hi[n], (n, lo[n], x0[n], hi[n])
        assert lo[n] < getattr(truth, n) < hi[n], (n, getattr(truth, n), lo[n], hi[n])
    bx, by = P.phase_box(base)
    assert abs(truth.est_phase_px) < bx and abs(truth.est_phase_py) < by


def test_the_pa32_a0_box_would_clamp_a_tv():
    """Why the boxes scale: a 65-inch 16x9 TV's zone is 16x the PA32's area, so its A0 lies above the PA32's 6000 px²."""
    g = _zoo("tv16x9")
    truth = P.SyntheticFaldPanel.hidden(g).params
    assert truth.stat_area0_px2 > P.STAGE_A_HI["stat_area0_px2"]
    assert P.stage_a_box(g.base_params())[2]["stat_area0_px2"] > 4 * truth.stat_area0_px2


@pytest.mark.slow
@pytest.mark.parametrize("key", sorted(ZOO))
def test_zoo_fit_recovers_the_panel_with_diagnostics(key):
    g = _zoo(key)
    panel, base, items, dc = _synthetic_items(g)
    res = P.run_fit(base, items, quick=True, knots="never", fit_drive_k=not dc, log=lambda *a: None)
    sa, sb = res["stage_a"], res["stage_b"]
    for st in (sa, sb):
        d = st["diagnostics"]
        assert {"status", "success", "nfev", "optimality", "cond_J", "at_bound", "unidentified"} <= set(d)
        assert d["nfev"] > 0 and d["cond_J"] is not None and math.isfinite(d["cond_J"])
    assert "stat_area0_px2" not in sa["at_bound"] and "stat_area0_px2" not in (sb.get("at_bound") or [])
    t = panel.params
    a0 = res["params"]["stat_area0_px2"]
    assert 0.5 * t.stat_area0_px2 < a0 < 2.0 * t.stat_area0_px2, (a0, t.stat_area0_px2)
    lo, hi = P.stage_a_box(base)[1:]
    assert lo["stat_area0_px2"] * 1.05 < sa["stat_area0_px2"] < hi["stat_area0_px2"] * 0.95
    cw = base.cell_w
    assert abs(sb["est_phase_px"] - t.est_phase_px) < 0.15 * cw, (sb["est_phase_px"], t.est_phase_px)
    assert abs(sb["est_scale_mm"] / t.est_scale_mm - 1.0) < 0.35
    held = {k: v["mean_abs"] for k, v in res["heldout"].items()}
    assert held and max(held.values()) < 5.0, held                       # pp / %
    assert held["rings@held"] < 3.0, held
    # quick fits stop on their budget: said in fit_warnings, flagged as --quick
    assert all(w["quick"] for w in res["fit_warnings"] if w["kind"] == "not_converged")


# ----------------------------------------------------------------------------- --express
@pytest.mark.parametrize("key", ["pa48x48", "tv16x9"])
def test_express_reads_less_and_keeps_validation_whole(key):
    g = _zoo(key)
    full, fast = P.plan_summary(g), P.plan_summary(g, express=True)
    assert fast["express"] and fast["total_reads"] < 0.8 * full["total_reads"]
    assert fast["minutes_est"] < 0.8 * full["minutes_est"]
    assert fast["reads"]["heldout"] == full["reads"]["heldout"] and fast["reads"]["verify"] == full["reads"]["verify"]
    for name in ("register", "grid", "drive", "leak", "rings"):
        assert fast["reads"][name] < full["reads"][name], name
    # Stage A / B stay identifiable: every Stage-A / Stage-B group of the full plan is still drawn
    groups = lambda ex: {p.group for n in ("drive", "leak", "rings") for p in P.make_plan(n, g, express=ex)}   # noqa: E731
    assert groups(True) == groups(False)


def test_pa32_time_model_matches_its_run_files():
    """The read-time model is fitted to the PA32UCXR HDR run files (≈ 19 min of measuring reads + verify)."""
    full = P.plan_summary(_pa32())
    assert 17.0 < full["minutes_est"] < 25.0 and full["total_reads"] == 269
    fast = P.plan_summary(_pa32(), express=True)
    assert 12.0 < fast["minutes_est"] < 18.0
    inh = P.plan_summary(_pa32(), inherited=True)
    assert inh["skipped_phases"] == list(P.INHERIT_SKIPS) and not set(P.INHERIT_SKIPS) & set(inh["reads"])
    assert inh["minutes_est"] < 0.6 * full["minutes_est"]


@pytest.mark.slow
def test_express_fit_is_still_accurate():
    g = _zoo("tv16x9")
    panel, base, items, dc = _synthetic_items(g, express=True)
    full_items = _synthetic_items(g)[2]
    assert len(items) < len(full_items)
    res = P.run_fit(base, items, quick=True, knots="never", fit_drive_k=not dc, log=lambda *a: None)
    held = {k: v["mean_abs"] for k, v in res["heldout"].items()}
    assert held and max(held.values()) < 4.0 and held["rings@held"] < 3.0, held
    a0 = res["params"]["stat_area0_px2"]
    assert 0.5 * panel.params.stat_area0_px2 < a0 < 2.0 * panel.params.stat_area0_px2


# ----------------------------------------------------------------------------- identity panel file
@pytest.mark.parametrize("transfer", ["pq", "gamma"])
def test_identity_panel_file_reads_back_strict(tmp_path, transfer):
    from dlc.fald.panelfile import read_panel_file
    kw = {"transfer": "gamma", "bit_depth": 8, "white_nits": 120.0, "sdr_gamma": 2.2} if transfer == "gamma" else {}
    g = P.PanelGeometry.from_diagonal(width=2560, height=1440, cols=32, rows=18, diagonal_in=32.0, meter=(1250, 750), **kw)
    out = tmp_path / "identity.bin"
    info = P.export_identity_panel_file(g, out)
    assert info["identity"] and info["gain_clip"] == [1.0, 1.0] and out.exists()
    o = read_panel_file(out, strict_runtime=True)
    assert o["gainMin"] == o["gainMax"] == 1.0 and o["tmin"] == 0.0
    assert info["format"] == ("FLD3" if transfer == "gamma" else "FLD1")


def test_preflight_writes_the_identity_panel_file(tmp_path):
    ctx = create_run("SDR", display="sim", run_dir=tmp_path / "run")
    out = tmp_path / "id" / "sim_identity.bin"
    out.parent.mkdir()
    res = _run(ctx, "preflight", write_identity_panel=str(out))
    assert res.status == "ran", res.as_dict()
    assert out.exists() and res.metrics["identity_panel"]["format"] == "FLD3"
    assert any("identity panel file" in a for a in res.actions_taken)


# ----------------------------------------------------------------------------- drift interpolation + noise weights
def _drift_case(t_stamps=True, end_y=110.0):
    g = P.PanelGeometry.from_diagonal(width=1920, height=1080, cols=24, rows=24, diagonal_in=16.0, meter=(975, 555),
                                      white_nits=1000.0)
    bg = P._bg(g.grey(10.0))
    ref = P.Pattern("R:ref", "rings", [bg], g.grey(10.0), "aux")
    a = P.Pattern("R:a", "rings", [bg], g.grey(10.0), "ratio", "R:ref")
    b = P.Pattern("R:b", "rings", [bg], g.grey(10.0), "ratio", "R:ref")
    end = P.Pattern("R:ref_end", "rings", [bg], g.grey(10.0), "aux")
    late = P.Pattern("R:late", "rings@area", [bg], g.grey(10.0), "ratio", "R:ref")
    pats = [ref, a, b, end, late]
    ts = (0.0, 2.5, 7.5, 10.0, 14.0) if t_stamps else (None,) * 5
    ys = (100.0, 50.0, 50.0, end_y, 50.0)
    reads = {p.name: P.Read(p.name, (y, y, y), 0.0, None, t) for p, y, t in zip(pats, ys, ts)}
    return pats, reads


def test_drift_ref_interpolates_in_time_then_order_then_falls_back():
    pats, reads = _drift_case()
    by = {p.name: p for p in pats}
    assert P.drift_ref(pats, reads, by["R:a"]) == (pytest.approx(102.5), "time")
    assert P.drift_ref(pats, reads, by["R:b"]) == (pytest.approx(107.5), "time")
    assert P.drift_ref(pats, reads, by["R:late"]) == (pytest.approx(110.0), "time")          # clamped past the twin
    pats2, reads2 = _drift_case(t_stamps=False)                                            # files before the stamp
    assert P.drift_ref(pats2, reads2, by["R:a"]) == (pytest.approx(100.0 + 10.0 / 3), "order")
    del reads["R:ref_end"]                                                                 # one usable twin: the mean
    y, rule = P.drift_ref(pats, reads, by["R:a"])
    assert rule == "mean" and y == pytest.approx(100.0)
    pats3, reads3 = _drift_case(end_y=0.0)                                                 # a twin at the floor
    assert P.drift_ref(pats3, reads3, by["R:a"])[1] == "mean"


def test_build_items_uses_the_interpolated_reference_and_noise_weights():
    pats, reads = _drift_case()
    items = {d["name"]: d for d in P.build_items(pats, reads, (975.0, 555.0), floor_nits=0.0, weight=False)}
    assert items["R:a"]["y"] == pytest.approx(50.0 / 102.5) and items["R:a"]["ref_rule"] == "time"
    static = {d["name"]: d for d in P.build_items(pats, reads, (975.0, 555.0), floor_nits=0.0, weight=False, drift="mean")}
    assert static["R:a"]["y"] == pytest.approx(50.0 / 105.0)
    assert P.noise_weight(100.0) == 1.0 and P.noise_weight(0.3) == 1.0
    assert P.noise_weight(0.03) == pytest.approx(0.1) and P.noise_weight(0.0) == 0.0


# ----------------------------------------------------------------------------- Stage B: the 2-D phase multistart
@pytest.mark.slow
def test_stage_b_phase_multistart_searches_both_axes():
    """The coarse grid scans phase x at y 0, then phase y at the best x: a truth half a zone off in y is started next
    to (the old grid only ever started y at 0), and the refine lands on it."""
    g = P.PanelGeometry.from_diagonal(width=1920, height=1080, cols=24, rows=24, diagonal_in=16.0, meter=(975, 555),
                                      white_nits=1000.0)
    panel = P.SyntheticFaldPanel.hidden(g, est_phase_px=-30.0, est_phase_py=-20.0)
    cm = g.canvas_meter(panel.params)
    pats = P.plan_rings(g)
    reads = {p.name: P.Read(p.name, panel.read(p.shapes, cm)) for p in pats}
    items = [d for d in P.build_items(pats, reads, cm) if d["group"] in P.STAGE_B_GROUPS]
    start = replace(panel.params, est_phase_px=0.0, est_phase_py=0.0, est_scale_mm=15.0, est_aniso=1.0, drive_dim=0.1)
    res = P.fit_stage_b(P.Evaluator(start), items, quick=True, log=lambda *a: None)
    grid = res["phase_grid"]
    assert {r["phase_py"] for r in grid} - {0.0}, "phase y starts other than 0"
    best = min(grid, key=lambda r: r["rms"])
    assert best["phase_px"] == pytest.approx(P.PHASE_X_GRID_QUICK[0] * g.cell_w)
    assert best["phase_py"] == pytest.approx(P.PHASE_Y_GRID_QUICK[0] * g.cell_h)
    assert abs(res["est_phase_px"] + 30.0) < 4.0 and abs(res["est_phase_py"] + 20.0) < 4.0
    d = res["diagnostics"]
    assert d["nfev"] > 0 and math.isfinite(d["cond_J"])


def test_lsq_diagnostics_leaves_bound_and_dead_columns_out_of_the_condition_number():
    class R:                                             # a least_squares result, by hand
        status, success, nfev, optimality, message = 1, True, 7, 1e-9, "ok"
        jac = np.array([[1.0, 0.0, 1e3, 5.0], [0.0, 1.0, 0.0, 0.0], [1.0, 1.0, 1e3, 5.0]])
        active_mask = np.array([0, 0, 0, -1])
    d = P.lsq_diagnostics(R(), ["a", "b", "c", "d"])
    assert d["at_bound"] == ["d"] and d["unidentified"] == []
    assert d["cond_J"] > 1e6 and set(d["weakest_direction"]) == {"a", "c"}     # a and c are collinear (units do not hide it)
    R.jac = np.array([[1.0, 0.0, 0.0], [0.0, 2.0, 0.0], [1.0, 1.0, 0.0]])
    R.active_mask = np.array([0, 0, 0])
    d = P.lsq_diagnostics(R(), ["a", "b", "c"])
    assert d["unidentified"] == ["c"] and d["cond_J"] < 10.0 and math.isinf(d["cond_J_all"])
    w = P.diagnostics_warnings("stage_b", {**d, "status": 0}, quick=True)
    assert [x["kind"] for x in w] == ["not_converged"] and w[0]["quick"]


def test_stage_a_leaves_the_boost_regime_out_only_when_the_rest_pins_it():
    dark = [{"group": "leak0", "name": f"L{i}"} for i in range(9)] + [{"group": "lda_size", "name": f"S{i}"} for i in range(3)]
    boost = [{"group": "hole", "name": "H"}, {"group": "peak", "name": "P"}]
    groups, rule = P.stage_a_groups(dark + boost, boosted=False)
    assert rule == "boost_groups_excluded" and not set(P.STAGE_A_BOOST_GROUPS) & set(groups)
    groups, rule = P.stage_a_groups(boost + [{"group": "white", "name": "W"}], boosted=False)     # SDR white: nothing else
    assert rule == "boost_groups_kept" and set(P.STAGE_A_BOOST_GROUPS) <= set(groups)
    assert P.stage_a_groups(dark + boost, boosted=True) == (tuple(P.STAGE_A_GROUPS), "boost_table")


# ----------------------------------------------------------------------------- knot smoothing by CV
def _small_geo():
    return P.PanelGeometry.from_diagonal(width=1920, height=1080, cols=24, rows=24, diagonal_in=16.0, meter=(975, 555),
                                         white_nits=1000.0)


def test_second_differences():
    assert np.allclose(P._second_differences(np.array([0.0, 1.0, 2.0, 3.0])), 0.0)
    assert np.allclose(P._second_differences(np.array([0.0, 1.0, 0.0])), [-2.0])


def test_knot_lambda_cv_picks_the_lowest_score_on_disjoint_folds(monkeypatch):
    folds = []

    def fake_knots(ev, items, *, quick=False, log=print, lam=0.0):
        folds.append((lam, [d["name"] for d in items]))
        ev.set(est_aniso=1.0 + lam)                                  # the lambda leaves its mark on the evaluator
        return {"rms": 0.0, "lam": lam}

    monkeypatch.setattr(P, "fit_knots", fake_knots)
    monkeypatch.setattr(P, "residuals", lambda ev, items: np.full(len(items), abs(ev.params.est_aniso - 1.0 - 1e-2) + 0.1))
    items = [{"group": "rings", "name": f"R{i}"} for i in range(7)]
    sel = P.select_knot_lambda(_small_geo().base_params(), items, quick=True, log=lambda *a: None)
    assert sel["lam"] == pytest.approx(1e-2) and sel["folds"] == P.KNOT_CV_FOLDS
    assert [r["lam"] for r in sel["table"]] == sorted(P.KNOT_LAMBDAS)
    for _, train in folds:                                           # each fold leaves out every third item
        assert len(train) in (4, 5) and len(set(train)) == len(train)
    monkeypatch.setattr(P, "residuals", lambda ev, items: np.full(len(items), 0.1))     # a tie: the smaller lambda
    assert P.select_knot_lambda(_small_geo().base_params(), items, quick=True, log=lambda *a: None)["lam"] == 0.0


def test_knot_smooth_cv_never_sees_the_heldout_groups(monkeypatch):
    seen = {}

    def fake_a(ev, items, **kw):
        return {"tmin": ev.params.tmin, "stat_area0_px2": ev.params.stat_area0_px2, "rms": 0.0, "frozen": []}

    def fake_select(params, items, **kw):
        seen["cv_groups"] = sorted({d["group"] for d in items})
        return {"lam": 1e-3, "table": [], "folds": 3}

    def fake_knots(ev, items, *, quick=False, log=print, lam=0.0):
        seen["lam"] = lam
        return {"rms": 0.0, "lam": lam}

    monkeypatch.setattr(P, "fit_stage_a", fake_a)
    monkeypatch.setattr(P, "fit_stage_b", lambda ev, items, **kw: {"rms": 0.0, "stat_area0_px2": ev.params.stat_area0_px2})
    monkeypatch.setattr(P, "select_knot_lambda", fake_select)
    monkeypatch.setattr(P, "fit_knots", fake_knots)
    monkeypatch.setattr(P, "group_report", lambda ev, items: {})
    monkeypatch.setattr(P, "level_report", lambda ev, items: [])
    monkeypatch.setattr(P, "knots_gate", lambda *a, **k: (True, {"veto": [], "near_worse": [], "groups": {}, "rules": {}, "reasons": []}))
    monkeypatch.setattr(P, "residuals", lambda ev, items: np.zeros(len(items)))
    bg = [((40, 40, 40), P.FULL)]
    items = ([{"group": "rings", "name": f"R{i}", "base": bg, "y": 1.02, "w": 1.0} for i in range(4)]
             + [{"group": "rings@held", "name": "H1", "base": bg, "y": 1.01, "w": 1.0},
                {"group": "rings@diag", "name": "H2", "base": bg, "y": 1.01, "w": 1.0}])
    base = _small_geo().base_params(drive_curve=[(18.4, 0.078), (1850.0, 1.0)])
    res = P.run_fit(base, items, knots="always", knot_smooth="cv", log=lambda *a: None)
    assert seen["cv_groups"] == ["rings"] and seen["lam"] == 1e-3 and res["knots"]["smooth"]["lam"] == 1e-3
    seen.clear()
    res = P.run_fit(base, items, knots="always", knot_smooth="off", log=lambda *a: None)
    assert "cv_groups" not in seen and seen["lam"] == 0.0 and "smooth" not in res["knots"]


# ----------------------------------------------------------------------------- the stage tool (simulate)
_DEFAULTS = dict(monitor=1, mode="SDR", simulate=True, pipe="", zones="32x18", diagonal_in=32.0, px_mm=None, meter=None,
                 bit_depth=None, white_nits=1000.0, dogegen_server="127.0.0.1:28930", settle=0.0, profile=None,
                 no_native=False, quick=True, knots="never", verbose=False, name="sim", out=None, bin=None, fit_json=None,
                 keep_geometry=False, augment_regime="off", lum_fade=None, extended=False, inherit=None, express=False,
                 write_identity_panel=None, knot_smooth="off", fade_report=False)


def _ns(ctx, **over):
    return Namespace(**{**_DEFAULTS, "run": ctx.root, **over})


def _run(ctx, phase, **over):
    res = fald_profile.build(_ns(ctx, phase=phase, **over), ctx)
    _common.record_stage(ctx, res)
    return res


def _nothing_entered(ctx):
    st = _common.load_dlc_state(ctx)
    return "geometry" not in st.get("fald", {}) and not st.get("fald", {}).get("entered")


def test_preflight_requires_zones(tmp_path):
    ctx = create_run("SDR", display="sim", run_dir=tmp_path / "run")
    res = _run(ctx, "preflight", zones=None)
    assert res.status == "blocked" and res.anomalies[0].code == "zones_required", res.as_dict()
    assert "--zones" in res.anomalies[0].detail and _nothing_entered(ctx)
    # a --keep-geometry re-entry keeps the recorded grid (no --zones needed)
    assert _run(ctx, "preflight").status == "ran"
    again = _run(ctx, "preflight", zones=None, keep_geometry=True)
    assert again.status == "ran", again.as_dict()


def test_cli_has_no_zone_default():
    import dlc.stages.fald_profile as mod
    src = open(mod.__file__, encoding="utf-8").read()
    assert 'parser.add_argument("--zones", default=None' in src


def test_edge_lit_concern_rules():
    c = fald_profile.edge_lit_concern
    assert c(48, 48, 80, 45) is None and c(16, 9, 240, 240) is None and c(96, 54, 40, 40) is None
    assert "line" in c(2, 16) and "line" in c(16, 1)
    assert "zones in all" in c(4, 6)
    assert "longer" in c(8, 8, 480, 90) or "aspect" in c(8, 8, 480, 90)
    assert c(None, 8) is None
    pc = fald_profile.panel_class_concern
    assert pc("mini-LED IPS", 2304, grid=(48, 48), cell_px=(80, 45)) is None
    assert pc("mini-LED IPS", 32, grid=(2, 16), cell_px=(1280, 90)) == "edge_lit"
    assert pc("QD-OLED", None, grid=(2, 16)) == "oled"                         # the stronger concern first
    assert pc("edge-lit local dimming", None) is None                          # the tech string never decides edge-lit


def test_preflight_edge_lit_grid_is_a_panel_class_seam(tmp_path):
    ctx = create_run("SDR", display="sim", run_dir=tmp_path / "run")
    res = _run(ctx, "preflight", zones="16x2")
    assert res.status == "blocked" and res.anomalies[0].code == "panel_class", res.as_dict()
    seam = res.raw["seam"]
    assert seam["digest"]["concern"] == "edge_lit" and seam["digest"]["evidence"]["zones_grid"] == [16, 2]
    assert "EDGE-LIT" in seam["question"] and seam["recommendation"] == "abort"
    assert _nothing_entered(ctx)
    go = _run(ctx, "preflight", zones="16x2", decide=["fald_profile:panel_class=proceed=owner checked the spec sheet"])
    assert go.status == "ran", go.as_dict()


def test_preflight_records_express_and_the_plan(tmp_path):
    ctx = create_run("SDR", display="sim", run_dir=tmp_path / "run")
    full = _run(ctx, "preflight")
    assert full.status == "ran" and full.metrics["express"] is False
    ctx2 = create_run("SDR", display="sim", run_dir=tmp_path / "run2")
    fast = _run(ctx2, "preflight", express=True)
    assert fast.status == "ran" and fast.metrics["express"] is True
    assert _common.load_dlc_state(ctx2)["fald"]["express"] is True
    assert fast.metrics["plan"]["total_reads"] < full.metrics["plan"]["total_reads"]
    reg = _run(ctx2, "register")
    assert reg.status == "ran", reg.as_dict()
    g = fald_profile._geometry(_common.load_dlc_state(ctx2))
    raw = json.loads((ctx2.root / "fald" / "register.json").read_text(encoding="utf-8"))
    assert len(raw["patterns"]) == len(P.make_plan("register", g, express=True)) < len(P.make_plan("register", g))


# ----------------------------------------------------------------------------- --inherit
def _hdr_source_run(tmp_path, zones="16x9", diagonal=65.0):
    """An HDR profiling run on the simulated 4K monitor 0, through fit (quick)."""
    ctx = create_run("HDR", display="sim", run_dir=tmp_path / "hdr")
    ctl = _common.make_controller(_ns(ctx, monitor=0, mode="HDR"), ctx)
    ctl.call("windows.set_hdr", {"monitor": 0, "enable": True})
    over = dict(monitor=0, mode="HDR", zones=zones, diagonal_in=diagonal, white_nits=1000.0)
    for ph in ("preflight", "register", "grid", "drive", "leak", "rings", "fit"):
        res = _run(ctx, ph, **over)
        assert res.status == "ran", (ph, res.as_dict())
    return ctx, over


@pytest.mark.slow
def test_inherit_runs_sdr_on_the_hdr_runs_panel_geometry(tmp_path):
    src, _ = _hdr_source_run(tmp_path)
    src_st = _common.load_dlc_state(src)
    src_fit = json.loads(open(src_st["fald"]["fit_path"], encoding="utf-8").read())
    ctx = create_run("SDR", display="sim", run_dir=tmp_path / "sdr")
    over = dict(monitor=0, mode="SDR", zones="16x9", diagonal_in=None, white_nits=None)
    pre = _run(ctx, "preflight", inherit=str(src.root), **over)
    assert pre.status == "ran", pre.as_dict()
    st = _common.load_dlc_state(ctx)
    rec = st["fald"]["inherit"]
    assert rec["run"] == str(src.root.resolve()) and rec["mode"] == "HDR"
    assert rec["meter"] == list(src_st["fald"]["geometry"]["meter"]) == list(st["fald"]["geometry"]["meter"])
    assert st["fald"]["geometry"]["px_mm"] == pytest.approx(src_st["fald"]["geometry"]["px_mm"])
    for k in P.INHERITED_STAGE_A:
        assert rec["stage_a"][k] == pytest.approx(src_fit["params"][k])
    assert set(rec["grid"]) >= {"origin_x_px", "origin_y_px"}
    assert pre.advice["default_policy_verdict"] == "proceed_to_drive" and pre.metrics["plan"]["inherited"]
    # register / grid / leak: skipped, nothing shown
    for ph in ("register", "grid", "leak"):
        res = _run(ctx, ph, **over)
        assert res.status == "ran" and res.metrics["inherited"] and not (ctx.root / "fald" / f"{ph}.json").exists()
        assert _common.load_dlc_state(ctx)["fald"]["phases"][ph]["status"] == "skipped"
    drv = _run(ctx, "drive", **over)
    assert drv.status == "ran", drv.as_dict()
    assert drv.preconditions.get("transport_ok") is True and drv.metrics["floor_nits"] is not None
    assert drv.advice["default_policy_verdict"] == "proceed_to_rings"
    names = [p["name"] for p in json.loads((ctx.root / "fald" / "drive.json").read_text(encoding="utf-8"))["patterns"]]
    assert not any(n.startswith(("DRV:lum", "DRV:size", "DRV:sliver", "DRV:hole", "DRV:peak")) for n in names)
    for ph in ("rings", "fit", "heldout"):
        res = _run(ctx, ph, **over)
        assert res.status == "ran", (ph, res.as_dict())
        if ph == "fit":
            fit = res
    fitj = json.loads(open(_common.load_dlc_state(ctx)["fald"]["fit_path"], encoding="utf-8").read())
    assert fitj["stage_a"] is None and fitj["inherit"]["run"] == rec["run"]
    for k in P.INHERITED_STAGE_A:
        assert fitj["params"][k] == pytest.approx(rec["stage_a"][k])
    assert fitj["stage_a_inherited"] and fit.metrics["stage_a_inherited"]
    assert fitj["params"]["transfer"] == "gamma"
    held = {k: v["mean_abs"] for k, v in fitj["heldout"].items()}
    assert held and max(held.values()) < 5.0, held
    exp = _run(ctx, "export", out=str(tmp_path / "export"), lum_fade="keep", **over)
    assert exp.status == "ran" and exp.metrics["format"] == "FLD3"


@pytest.mark.slow
def test_inherit_refuses_a_different_panel(tmp_path):
    src, _ = _hdr_source_run(tmp_path)
    # another zone grid on the same monitor
    ctx = create_run("SDR", display="sim", run_dir=tmp_path / "zones")
    res = _run(ctx, "preflight", inherit=str(src.root), monitor=0, zones="32x18", diagonal_in=None)
    assert res.status == "blocked" and res.anomalies[0].code == "inherit_mismatch" and "zones" in res.anomalies[0].detail
    assert _nothing_entered(ctx)
    # another resolution (the simulated 1440p monitor 1)
    ctx = create_run("SDR", display="sim", run_dir=tmp_path / "res")
    res = _run(ctx, "preflight", inherit=str(src.root), monitor=1, zones="16x9", diagonal_in=None)
    assert res.status == "blocked" and res.anomalies[0].code == "inherit_mismatch" and "3840x2160" in res.anomalies[0].detail
    # another pixel pitch
    ctx = create_run("SDR", display="sim", run_dir=tmp_path / "pitch")
    res = _run(ctx, "preflight", inherit=str(src.root), monitor=0, zones="16x9", diagonal_in=32.0)
    assert res.status == "blocked" and res.anomalies[0].code == "inherit_mismatch" and "pitch" in res.anomalies[0].detail


def test_inherit_refuses_a_bad_source_and_a_moved_meter(tmp_path):
    ctx = create_run("SDR", display="sim", run_dir=tmp_path / "run")
    res = _run(ctx, "preflight", inherit=str(tmp_path / "nowhere"))
    assert res.status == "blocked" and res.anomalies[0].code == "inherit_source" and _nothing_entered(ctx)
    half = create_run("SDR", display="sim", run_dir=tmp_path / "half")
    assert _run(half, "preflight").status == "ran"                     # never registered nor fitted
    res = _run(ctx, "preflight", inherit=str(half.root))
    assert res.status == "blocked" and res.anomalies[0].code == "inherit_source" and "not a completed" in res.anomalies[0].detail
    res = _run(ctx, "preflight", inherit=str(half.root), meter="1000,700")
    assert res.status == "blocked" and res.anomalies[0].code == "inherit_arg"
    res = _run(ctx, "preflight", inherit=str(half.root), keep_geometry=True)
    assert res.status == "blocked" and res.anomalies[0].code == "inherit_arg"


def test_inherit_from_fit_checks_the_grid_and_the_fit():
    g = P.PanelGeometry.from_diagonal(width=3840, height=2160, cols=16, rows=9, diagonal_in=65.0, meter=(1890, 1110))
    fit = {"params": P.params_dict(g.base_params())}
    geo = g.as_dict()
    rec, why = P.inherit_from_fit(fit, geo, g)
    assert why is None and rec["meter"] == [1890, 1110] and set(rec["stage_a"]) == set(P.INHERITED_STAGE_A)
    assert P.inherit_from_fit(fit, {**geo, "cols": 32}, g)[0] is None
    assert "zones" in P.inherit_from_fit(fit, {**geo, "cols": 32}, g)[1]
    assert P.inherit_from_fit(fit, {**geo, "width": 2560}, g)[0] is None
    bad = {"params": {**fit["params"], "tmin": float("nan")}}
    assert "tmin" in P.inherit_from_fit(bad, geo, g)[1]
    assert P.make_plan("drive", g, inherited=True) and not any(
        p.group in fald_profile_dark_groups() for p in P.make_plan("drive", g, inherited=True))


def fald_profile_dark_groups():
    return set(P.DARK_DRIVE_GROUPS)


# ----------------------------------------------------------------------------- resumable verify
def _export_identity_as_fit(ctx, tmp_path):
    st = _common.load_dlc_state(ctx)
    g = fald_profile._geometry(st)
    fit_path = ctx.root / "fald" / "fald_fit_result.json"
    fit_path.parent.mkdir(parents=True, exist_ok=True)
    fit_path.write_text(json.dumps({"params": P.params_dict(P.identity_panel_params(g))}, default=float), encoding="utf-8")
    bin_path = (tmp_path / "export" / "sim_identity.bin").resolve()
    bin_path.parent.mkdir(parents=True, exist_ok=True)
    P.export_identity_panel_file(g, bin_path)
    st["fald"].update({"fit_path": str(fit_path), "bin_path": str(bin_path), "export_fit_json": str(fit_path)})
    _common.save_dlc_state(ctx, st)
    return bin_path


def test_verify_is_incremental_and_resumes(tmp_path, monkeypatch):
    ctx = create_run("SDR", display="sim", run_dir=tmp_path / "run")
    assert _run(ctx, "preflight").status == "ran"
    _export_identity_as_fit(ctx, tmp_path)
    n_pats = len(P.plan_verify(fald_profile._geometry(_common.load_dlc_state(ctx))))
    calls = {"n": 0}
    real = fald_profile._cancel_requested

    def cancel_after_five(c):
        calls["n"] += 1
        return calls["n"] > 5 or real(c)

    monkeypatch.setattr(fald_profile, "_cancel_requested", cancel_after_five)
    first = _run(ctx, "verify")
    assert first.status == "failed" and first.anomalies[0].code == "cancelled"
    raw = json.loads((ctx.root / "fald" / "verify_reads.json").read_text(encoding="utf-8"))
    assert raw["complete"] is False and len(raw["reads"]) == 5 and raw["resume_key"]
    assert (ctx.root / "fald" / "verify_reads_id.json").exists() and (ctx.root / "fald" / "verify_reads_on.json").exists()
    monkeypatch.setattr(fald_profile, "_cancel_requested", real)
    second = _run(ctx, "verify")
    assert second.status == "ran", second.as_dict()
    assert second.metrics["resumed"] == 5 and second.metrics["reads"] == 3 * n_pats
    assert "scorecard" in second.metrics and (ctx.root / "fald" / "verify.json").exists()
    rows = json.loads((ctx.root / "fald" / "verify.json").read_text(encoding="utf-8"))["rows"]
    assert len(rows) == n_pats and all(r["off"] is not None and r["on"] is not None for r in rows)
    # identity file: ON reads what ID reads (gain 1..1) — the identity regime check needs no fitted file
    flats = second.metrics["flat_on_over_id"]
    assert flats and all(abs(v - 1.0) < 0.02 for v in flats.values() if v is not None)
    # a complete file is never resumed: a third verify reads everything again
    third = _run(ctx, "verify")
    assert third.status == "ran" and "resumed" not in third.metrics
