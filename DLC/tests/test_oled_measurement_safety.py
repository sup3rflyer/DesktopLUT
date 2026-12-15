"""Measuring an emissive panel safely (O-F3 .. O-F6), gated on a synthetic OLED (O-F8).

``dlc.synthetic_oled.OledSyntheticPanel`` does the four things an OLED does that the mini-LED the
loop was built on does not: a power limiter (ABL), light that falls with heat, static dimming, and a
wear ledger. The first tests pin the panel itself; the rest drive the measure loop, the characterize
thermal phase and the drift watch against it, with the profile's panel class deciding the policy
(``dlc.panel_emission``). A backlit panel's behaviour is pinned beside each emissive case.
"""

from __future__ import annotations

import datetime
import json
from dataclasses import replace
from pathlib import Path

import numpy as np
import pytest

from dlc import calibration_profile as cp
from dlc.calibrate import AutoAdjudicator, Calibration
from dlc.characterize import (NO_SOAK_THERMAL_MAX_BLOCKS, CharacterizeConfig, run_characterization)
from dlc.characterize import config_for_panel as characterize_config_for_panel
from dlc.controller import CalibrationController
from dlc.dogegen_server import daemon_defaults, window_area_pct
from dlc.drift import evaluate_drift, normalized_channels
from dlc.engine.patches import Transfer, to_signal
from dlc.measure_loop import MeasureLoopConfig, MeasurePatch, SyntheticPanel, run_measure_loop
from dlc.panel_emission import EMISSIVE_DRIFT_LUMINANCE, EMISSIVE_WINDOW_AREA_PCT, panel_class, thermal_policy
from dlc.runs import create_run
from dlc.synthetic_oled import OledSyntheticPanel

PEAK = 800.0
SDR = Transfer.power(gamma=2.2, peak_nits=PEAK, bit_depth=10)
WHITE, GREY, RED = (1023, 1023, 1023), (512, 512, 512), (1023, 0, 0)


def _patch(cv, label="p") -> MeasurePatch:
    return MeasurePatch(label=label, rgb=cv, signal=to_signal([cv], SDR)[0])


def _oled(**kw) -> OledSyntheticPanel:
    kw.setdefault("heat_droop", 0.0)
    return OledSyntheticPanel(transfer=SDR, peak_nits=PEAK, **kw)


# ---------------------------------------------------------------------------------------------
# the synthetic panel
# ---------------------------------------------------------------------------------------------

def test_the_power_limiter_dims_by_how_much_of_the_screen_is_lit():
    small = _oled(window_area_pct=10.0)(_patch(WHITE))
    full = _oled(window_area_pct=100.0)(_patch(WHITE))
    assert small.xyz[1] == pytest.approx(PEAK, rel=1e-3)                 # a 10 % window reads the peak
    assert full.xyz[1] == pytest.approx(0.25 * PEAK, rel=1e-3)           # full field: the limit
    assert full.yxy[1:] == pytest.approx(small.yxy[1:], abs=1e-9)        # dimmer, not another colour
    # below the limit a full-field picture is not touched
    panel = _oled(window_area_pct=100.0)
    grey = panel(_patch(GREY))
    assert grey.xyz[1] == pytest.approx(PEAK * (512 / 1023) ** 2.2, rel=1e-3)
    assert panel.ledger["limited_reads"] == 0


def test_a_wrgb_panels_colours_stop_short_of_its_white():
    wrgb, rgb = _oled(window_area_pct=10.0, subpixel="rgbw"), _oled(window_area_pct=10.0, subpixel="rgb")
    assert wrgb(_patch(RED)).xyz[1] == pytest.approx(rgb(_patch(RED)).xyz[1] / 1.35, rel=1e-3)
    assert wrgb(_patch(WHITE)).xyz[1] == pytest.approx(rgb(_patch(WHITE)).xyz[1], rel=1e-9)


def test_heat_lowers_the_light_and_leaves_the_balance_alone():
    # white in a 25 % window sits exactly at the limiter: the panel warms all the way
    panel = _oled(window_area_pct=25.0, heat_droop=0.05, thermal_rate=0.2)
    first = panel(_patch(WHITE))
    for _ in range(60):
        last = panel(_patch(WHITE))
    assert last.xyz[1] / first.xyz[1] == pytest.approx(0.95 / (1 - 0.05 * 0.2), rel=1e-3)
    a, b = normalized_channels(first.xyz), normalized_channels(last.xyz)
    assert max(abs(a[ch] - b[ch]) for ch in a) < 1e-9
    # ... which is why a balance-only drift watch cannot see it, and a luminance one can
    assert not evaluate_drift(stabilized_xyz=first.xyz, current_xyz=last.xyz, delta_threshold=0.004).repeat
    seen = evaluate_drift(stabilized_xyz=first.xyz, current_xyz=last.xyz, delta_threshold=0.004,
                          luminance_threshold=0.02)
    assert seen.repeat and seen.luminance_trip and seen.luminance_delta == pytest.approx(-0.040, abs=0.002)


def test_a_picture_that_does_not_change_is_dimmed_and_a_new_one_is_not():
    panel = _oled(window_area_pct=10.0, static_after_s=5.0, static_floor=0.7, static_rate=0.5)
    reads = [panel(_patch(GREY)).xyz[1] for _ in range(20)]              # one read a second
    assert reads[4] == pytest.approx(reads[0])                           # not yet
    assert reads[-1] == pytest.approx(0.7 * reads[0], rel=1e-3)          # dimmed to the floor
    assert panel(_patch((500, 500, 500))).xyz[1] > 0.9 * reads[0]        # a new picture: full light again
    assert panel.ledger["static_dimmed_reads"] == 14 and panel.ledger["longest_hold_s"] == 19.0


def test_the_ledger_counts_what_a_run_did_to_the_panel():
    panel = _oled(window_area_pct=25.0)
    for cv in (GREY, WHITE, (0, 0, 0)):
        panel(_patch(cv))
    led = panel.ledger
    assert led["reads"] == 3 and led["max_cv"] == 1023
    assert led["max_power"] == pytest.approx(0.25, abs=1e-6)             # white in a 25 % window
    assert led["light_seconds"] > 0.0
    # time can be injected: holds are measured on the caller's clock
    ticks = iter([0.0, 30.0, 90.0])
    clocked = _oled(window_area_pct=10.0, clock=lambda: next(ticks))
    for _ in range(3):
        clocked(_patch(GREY))
    assert clocked.ledger["longest_hold_s"] == 90.0


# ---------------------------------------------------------------------------------------------
# O-F3: the class decides the thermal policy; an emissive panel is never driven above its content
# ---------------------------------------------------------------------------------------------

def _calibration(tmp_path: Path, name: str, *, tech: str, mode: str = "SDR", **kw) -> Calibration:
    base = cp.Profile.synthetic(output_dir=str(tmp_path / "results"))
    display = base.displays[0]
    profile = replace(base, displays=(replace(display, panel=replace(display.panel, tech=tech)),))
    ctx = create_run(mode, display="synthetic", run_dir=tmp_path / name)
    kw.setdefault("measure", SyntheticPanel(transfer=SDR, start_temp=1.0, cold_blue_gain=1.0))
    calib = Calibration(ctx=ctx, profile=profile, monitor=0, mode=mode,
                        controller=CalibrationController.mock(), adjudicator=AutoAdjudicator(),
                        run_date=datetime.date(2026, 12, 15), **kw)
    calib.target_name = "srgb_g22"            # what preflight would resolve
    return calib


def test_the_panels_class_decides_the_loops_thermal_config(tmp_path: Path):
    oled = _calibration(tmp_path, "oled", tech="WOLED")._loop_config_for(None)
    assert (oled.preheat_allow_soak, oled.preheat_k_start, oled.soak_own_content) == (False, 1.0, True)
    assert oled.drift_luminance_threshold == EMISSIVE_DRIFT_LUMINANCE
    # the mini-LED the loop was built on: every one of those is the config's own default
    lcd = _calibration(tmp_path, "lcd", tech="mini-LED IPS")._loop_config_for(None)
    plain = MeasureLoopConfig()
    for name in ("preheat_allow_soak", "preheat_k_start", "soak_own_content", "drift_luminance_threshold"):
        assert getattr(lcd, name) == getattr(plain, name)
    assert (plain.preheat_allow_soak, plain.preheat_k_start, plain.soak_own_content,
            plain.drift_luminance_threshold) == (True, 1.6, False, None)


_SET = [(1023, 0, 0), (0, 1023, 0), (0, 0, 1023), (300, 300, 300), (600, 600, 600), (800, 200, 100)] * 3


def _preheated_run(panel, **cfg):
    loads: list[tuple[int, int, int]] = []

    def measure(patch):
        if patch.label == "thermal_load":
            loads.append(tuple(patch.rgb))
        return panel(patch)

    result = run_measure_loop(patches=_SET, transfer=SDR, measure=measure,
                              config=MeasureLoopConfig(preheat="always", **cfg))
    return result, loads


def test_an_emissive_panels_preheat_shows_the_runs_own_patches_and_nothing_brighter(tmp_path: Path):
    overrides = _calibration(tmp_path, "oled", tech="QD-OLED")._panel_thermal_overrides()
    panel = _oled(window_area_pct=10.0, heat_droop=0.05)
    result, loads = _preheated_run(panel, **overrides)
    assert loads and set(loads) <= set(_SET)                       # its own pictures, at their own level
    assert (result.digest.get("preheat") or {}).get("soak_policy") == {"allow_soak": False,
                                                                        "carried_warm": False}
    # The backlit rule on the same set: a neutral stand-in of each patch's brightest channel. On an
    # emissive panel that is a white where the run shows a blue: three subpixels lit for one.
    _result, stand_ins = _preheated_run(_oled(window_area_pct=10.0, heat_droop=0.05))
    assert (1023, 1023, 1023) in stand_ins and (1023, 0, 0) not in stand_ins


def test_a_cold_panel_that_may_not_be_soaked_is_held_at_its_content_in_the_characterize_phase():
    PQ = Transfer.pq(bit_depth=10)
    fast = CharacterizeConfig(noise_levels=(1.0, 0.2), noise_reads=5, black_reads=2, primary_reads=2,
                              warmup_observe_reads=10, creep_reads=3, eotf_reads=0, thermal_max_blocks=40)
    emissive = thermal_policy(panel_class({"panel": {"emission": "oled"}}))
    backlit = thermal_policy(panel_class({"panel": {"backlight_zones": 2304}}))
    assert characterize_config_for_panel(fast, backlit) is fast    # untouched, and None stays None
    assert characterize_config_for_panel(None, backlit) is None
    held = characterize_config_for_panel(fast, emissive)
    assert (held.thermal_allow_soak, held.thermal_k_start) == (False, 1.0)
    assert held.thermal_max_blocks == NO_SOAK_THERMAL_MAX_BLOCKS
    assert characterize_config_for_panel(None, emissive).thermal_max_blocks == NO_SOAK_THERMAL_MAX_BLOCKS
    assert characterize_config_for_panel(replace(fast, thermal_max_blocks=10), emissive).thermal_max_blocks == 10

    def thermal_loads(cfg):
        # a panel that reads COLD: the stress that makes the controller reach for heat
        panel = SyntheticPanel(transfer=PQ, load_thermal=True, start_temp=0.0)
        seen: list[tuple[int, int, int]] = []

        def measure(patch):
            if patch.label == "thermal_load":
                seen.append(tuple(patch.rgb))
            return panel(patch)

        ticks = iter(range(10 ** 9))
        res = run_characterization(measure=measure, transfer=PQ, config=cfg, clock=lambda: 0.1 * next(ticks))
        return set(seen), res

    content, held_res = thermal_loads(held)
    assert len(content) == 8                                       # five greys and three primaries, as given
    soaked, _ = thermal_loads(fast)
    assert soaked - content                                        # the default drives scaled-up pictures
    assert held_res.dip is not None


# ---------------------------------------------------------------------------------------------
# O-F5: the drift watch sees light, not only balance
# ---------------------------------------------------------------------------------------------

def _heating_run(ndjson: Path, **cfg):
    # dim greys, then whites that heat the panel, then dim greys again: the neutral reference reads
    # the same balance throughout and several percent less light after the whites
    codes = (120, 160, 200, 240, 280, 320, 360, 400)
    patches = ([(c, c, c) for c in codes] + [(1023 - i,) * 3 for i in range(16)]
               + [(c + 7,) * 3 for c in codes])
    panel = _oled(window_area_pct=25.0, heat_droop=0.08, thermal_rate=0.2)
    result = run_measure_loop(patches=patches, transfer=SDR, measure=panel, ndjson_path=ndjson,
                              config=MeasureLoopConfig(preheat="never", **cfg))
    return result, panel


def test_a_balance_only_watch_does_not_see_an_emissive_panel_dim_and_a_luminance_watch_does(tmp_path: Path):
    blind, _ = _heating_run(tmp_path / "blind.ndjson")
    assert blind.drift_episodes == 0
    seen, _ = _heating_run(tmp_path / "seen.ndjson", drift_luminance_threshold=EMISSIVE_DRIFT_LUMINANCE)
    assert seen.drift_episodes >= 1
    # the row of the tripped check says it was the light that moved (and by how much)
    rows = [json.loads(line) for line in (tmp_path / "seen.ndjson").read_text(encoding="utf-8").splitlines()]
    trips = [r["drift"] for r in rows if r.get("note") == "drift_checkpoint" and r["drift"].get("luminance_trip")]
    assert trips and trips[0]["luminance_delta"] < -EMISSIVE_DRIFT_LUMINANCE     # the whites heated it: dimmer
    assert all(abs(t["luminance_delta"]) > EMISSIVE_DRIFT_LUMINANCE for t in trips)   # cooling back trips too
    assert all(t["max_delta"] < 0.004 for t in trips)                  # the balance never left its band
    blind_rows = [json.loads(line) for line in (tmp_path / "blind.ndjson").read_text(encoding="utf-8").splitlines()]
    assert not any("luminance_delta" in (r.get("drift") or {}) for r in blind_rows)


def test_the_record_of_a_drift_check_is_unchanged_without_a_luminance_watch():
    a = evaluate_drift(stabilized_xyz=(95.0, 100.0, 108.0), current_xyz=(94.0, 97.0, 108.0), delta_threshold=0.004)
    assert set(a.as_dict()) == {"coldest_channel", "channel_deltas", "max_channel_delta", "repeat", "reason"}
    b = evaluate_drift(stabilized_xyz=(95.0, 100.0, 108.0), current_xyz=(94.0, 97.0, 108.0), delta_threshold=0.004,
                       luminance_threshold=0.02)
    assert b.as_dict()["luminance_trip"] is True and b.luminance_delta == pytest.approx(-0.03)
    assert (a.repeat, a.max_channel_delta, a.coldest_channel) == (b.repeat, b.max_channel_delta, b.coldest_channel)


def test_the_thermal_track_is_judged_on_both_chromaticity_axes():
    from dlc import refine_convergence, thermal_align

    def track(dx: float, dy: float) -> thermal_align.Track:
        rows = []
        for i in range(12):
            x, y = 0.3127 + dx * i / 11.0, 0.3290 + dy * i / 11.0
            rows.append((60.0 * i, [1 / 3, 1 / 3, 1 / 3], [x / y * 100.0, 100.0, (1 - x - y) / y * 100.0]))
        return thermal_align.Track(rgb=[512, 512, 512], rows=rows)

    along_y = thermal_align.track_stats(track(0.0, 0.004))
    assert along_y["span_x"] == pytest.approx(0.0, abs=1e-5) and along_y["span_y"] == pytest.approx(0.004, abs=1e-5)
    assert along_y["drift_y"] == pytest.approx(0.004, abs=1e-5) and along_y["noise_y"] < 1e-4
    assert along_y["tail_span_y"] == pytest.approx(0.004 * 4 / 11, abs=2e-5)
    # the floor a refine cannot beat is the axis the panel wanders on, not x by convention
    floor = refine_convergence.panel_floor_from_thermal({"measure:raw": {"evidence": {"track": along_y}}})
    assert floor.drift_xy == pytest.approx(along_y["tail_span_y"])
    # a record from before the y fields existed is read as it always was
    old = {k: v for k, v in thermal_align.track_stats(track(0.002, 0.004)).items()
           if k not in ("tail_span_y", "noise_y", "drift_y")}
    assert refine_convergence.panel_floor_from_thermal(
        {"measure:raw": {"evidence": {"track": old}}}).drift_xy == pytest.approx(old["tail_span_x"])


# ---------------------------------------------------------------------------------------------
# O-F4: the viewing-state model is refused where it is wrong in kind
# ---------------------------------------------------------------------------------------------

def test_the_viewing_state_model_is_refused_on_an_emissive_panel(tmp_path: Path):
    with pytest.raises(ValueError, match="not available for .* emissive panel"):
        _calibration(tmp_path, "oled", tech="WOLED", thermal_state="viewing")
    _calibration(tmp_path, "lcd", tech="mini-LED IPS", thermal_state="viewing")      # as before


def test_the_viewing_state_model_is_refused_on_a_global_backlight_named_only_by_its_tech(tmp_path: Path):
    """Red-team 2026-12-15: the profile read ``tech: "White-LED IPS"`` as a global backlight while the
    run's own class called it unknown, so ``--thermal-state viewing`` ran a mini-LED's fitted law on a
    panel with no content-driven thermal load at all."""
    def with_panel(name: str, **panel) -> Calibration:
        base = cp.Profile.synthetic(output_dir=str(tmp_path / "results"))
        display = base.displays[0]
        profile = replace(base, displays=(replace(display, panel=replace(display.panel, **panel)),))
        ctx = create_run("SDR", display="synthetic", run_dir=tmp_path / name)
        return Calibration(ctx=ctx, profile=profile, monitor=0, mode="SDR", controller=CalibrationController.mock(),
                           adjudicator=AutoAdjudicator(), run_date=datetime.date(2026, 12, 15),
                           measure=SyntheticPanel(transfer=SDR, start_temp=1.0, cold_blue_gain=1.0),
                           thermal_state="viewing")

    for name, tech in (("wled", "White-LED IPS"), ("va", "VA"), ("lcd", "LCD")):
        with pytest.raises(ValueError, match="not available for .* global backlight .* no law has been fitted"):
            with_panel(name, tech=tech)
    with pytest.raises(ValueError, match="global backlight"):                       # stated, over a tech that says otherwise
        with_panel("stated_global", tech="mini-LED IPS", backlight_zones=2304, emission="backlight_global")
    # zone-dimmed by its zone count or by the owner's statement, and a panel nothing describes: as before
    with_panel("zones", tech="IPS", backlight_zones=1152)
    with_panel("stated_local", tech="White-LED IPS", emission="backlight_local")
    with_panel("nothing", tech=None)
    # the same display, without the viewing state, runs as it always did
    plain = _calibration(tmp_path, "plain", tech="White-LED IPS")
    assert plain._panel_thermal_overrides() == {}


# ---------------------------------------------------------------------------------------------
# O-F6: nothing is left on an emissive panel while the run computes
# ---------------------------------------------------------------------------------------------

def test_an_emissive_panel_is_parked_after_a_measurement_set_and_after_a_probe_batch(tmp_path: Path):
    parks: list[str] = []
    oled = _calibration(tmp_path, "oled", tech="WOLED")
    oled.idle_park = lambda why: parks.append(why) or {"level": "black", "parked": True}
    oled._measure_set([(200, 200, 200), (700, 700, 700)], role="raw", ti3_name="t.ti3", ndjson_name="t.ndjson")
    assert parks == ["measure:raw done"]
    oled._probe_fn()(np.array([[0.2, 0.2, 0.2], [0.9, 0.1, 0.1]]))
    assert parks == ["measure:raw done", "probe batch done"]

    # a park that fails is the park's business: the stage goes on
    def broken(_why):
        raise RuntimeError("no window")
    oled.idle_park = broken
    assert oled._park_idle("x") is None

    # a backlit panel keeps its last patch (its picture is its thermal state), and so does a run
    # without a presenter of its own
    lcd = _calibration(tmp_path, "lcd", tech="mini-LED IPS")
    lcd.idle_park = lambda why: parks.append("lcd:" + why)
    lcd._measure_set([(200, 200, 200)], role="raw", ti3_name="t.ti3", ndjson_name="t.ndjson")
    assert not [p for p in parks if p.startswith("lcd:")]
    assert _calibration(tmp_path, "bare", tech="WOLED")._park_idle("x") is None


def test_the_patch_daemons_defaults_follow_the_panel():
    assert daemon_defaults(None, None, None) == (100, "mid")           # as it always was
    assert daemon_defaults("backlit", None, None) == (100, "mid")
    size, idle = daemon_defaults("emissive", None, None)
    assert idle == "black" and window_area_pct(size) == pytest.approx(EMISSIVE_WINDOW_AREA_PCT, abs=0.2)
    assert daemon_defaults("emissive", 100, "mid") == (100, "mid")     # what the command line says wins
