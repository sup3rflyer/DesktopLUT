"""Tests for the calibration profile (``dlc.calibration_profile``).

The profile is the skill ⊥ user-data boundary. Most of it is pure stdlib (lookups,
staleness, YAML loading); only the engine ``Target``/``Transfer`` builders need the
numpy/colour engine, so those are guarded with ``importorskip``.
"""

from __future__ import annotations

import datetime
from pathlib import Path

import pytest

from dlc import calibration_profile as cp
from dlc.decisions import MetricThresholds


# ---------------------------------------------------------------------------
# synthetic profile + lookups
# ---------------------------------------------------------------------------

def test_synthetic_profile_lookups():
    p = cp.Profile.synthetic()
    d = p.display_for(0)
    assert d.primary is True
    assert d.argyll_display == 1
    assert d.temperamental_channel == "B"
    assert d.settle_delta_de == 0.3
    assert p.primary_display().name == d.name
    assert p.target_for(0, "SDR").name == "srgb_g22"
    assert p.target_for(0, "SDR").luminance_nits == 120.0


def test_short_name_heuristic_and_override():
    p = cp.Profile.synthetic()
    d = p.display_for(0)
    # heuristic: no digit-bearing token in "Synthetic mini-LED" ⇒ the last token
    assert d.short_name == "mini-LED"
    # an explicit quirk wins
    d.quirks["short_name"] = "PA32UCXR"
    assert d.short_name == "PA32UCXR"


def test_drift_headroom_defaults_and_overrides():
    p = cp.Profile.synthetic()
    d = p.display_for(0)
    # unset ⇒ the documented default
    assert d.drift_headroom == cp.DEFAULT_DRIFT_HEADROOM
    # a valid quirk overrides
    d.quirks["drift_headroom"] = 2.5
    assert d.drift_headroom == 2.5
    # malformed / non-positive values fall back to the default (never disable the watch)
    d.quirks["drift_headroom"] = "nope"
    assert d.drift_headroom == cp.DEFAULT_DRIFT_HEADROOM
    d.quirks["drift_headroom"] = 0
    assert d.drift_headroom == cp.DEFAULT_DRIFT_HEADROOM


def test_display_for_unknown_monitor_raises():
    p = cp.Profile.synthetic(monitor=0)
    with pytest.raises(KeyError):
        p.display_for(5)


def test_target_white_is_numeric_d65_by_default():
    p = cp.Profile.synthetic()
    assert p.target("srgb_g22").white_xy() == cp.D65_XY


def test_white_xy_override_takes_precedence():
    spec = cp.TargetSpec(name="t", white_xy_override=(0.308, 0.325))
    assert spec.white_xy() == (0.308, 0.325)


# ---------------------------------------------------------------------------
# resolve_white — the white-point resolver (HANDOFF item 7)
# ---------------------------------------------------------------------------

def _fake_white_fn(spd_file, *, strength, observer, anchor):
    """A deterministic SPD→white stand-in (no numpy/colour) for the resolver tests —
    returns a fixed cooler "CRT-like" white and echoes the dials."""
    return {"xy": (0.3080, 0.3250), "cct": 6800.0, "duv": 0.003,
            "observer": observer, "anchor": anchor}


def test_resolve_white_numeric_by_default():
    p = cp.Profile.synthetic()
    r = p.resolve_white(0, "srgb_g22")
    assert r.provenance == "numeric"
    assert r.xy == cp.D65_XY
    assert r.observer == "2015_2" and r.anchor == "reference"


def test_resolve_white_spd_path_uses_injected_fn(tmp_path):
    spd = tmp_path / "white.sp"
    spd.write_text("stub", encoding="utf-8")
    p = cp.Profile.synthetic(white_method="spd_crt_like", white_strength=0.5, white_spd=str(spd))
    r = p.resolve_white(0, "srgb_g22", white_fn=_fake_white_fn)
    assert r.provenance == "spd_crt_like"
    assert r.xy == (0.3080, 0.3250)
    assert r.cct == 6800.0 and r.strength == 0.5
    assert r.spd_file == str(spd)


def test_resolve_white_strength_zero_is_numeric(tmp_path):
    spd = tmp_path / "white.sp"
    spd.write_text("stub", encoding="utf-8")
    # spd_crt_like method but strength 0 ⇒ numeric D65 (no SPD load, no fn call).
    p = cp.Profile.synthetic(white_method="spd_crt_like", white_strength=0.0, white_spd=str(spd))
    r = p.resolve_white(0, "srgb_g22", white_fn=_fake_white_fn)
    assert r.provenance == "numeric"
    assert r.xy == cp.D65_XY


def test_resolve_white_falls_back_when_no_spd():
    # spd_crt_like + strength>0 but no SPD on hand ⇒ graceful numeric fallback, not a crash.
    p = cp.Profile.synthetic(white_method="spd_crt_like", white_strength=0.7, white_spd=None)
    r = p.resolve_white(0, "srgb_g22", white_fn=_fake_white_fn)
    assert r.provenance == "numeric"
    assert r.xy == cp.D65_XY
    assert "no white SPD" in r.note


def test_resolve_white_falls_back_when_spd_missing(tmp_path):
    p = cp.Profile.synthetic(white_method="spd_crt_like", white_strength=0.7,
                             white_spd=str(tmp_path / "absent.sp"))
    r = p.resolve_white(0, "srgb_g22", white_fn=_fake_white_fn)
    assert r.provenance == "numeric"
    assert "not found" in r.note


def test_resolve_white_override_beats_spd(tmp_path):
    spd = tmp_path / "white.sp"
    spd.write_text("stub", encoding="utf-8")
    spec = cp.TargetSpec(name="t", white_xy_override=(0.310, 0.331),
                         white=cp.WhiteSpec(method="spd_crt_like", correction_strength=1.0))
    p = cp.Profile(meter=cp.MeterConfig(),
                   displays=(cp.DisplayConfig(name="d", desktoplut_monitor=0, argyll_display=1,
                                              sdr_target="t", white_spd=str(spd)),),
                   targets={"t": spec})
    r = p.resolve_white(0, "t", white_fn=_fake_white_fn)
    assert r.provenance == "override"
    assert r.xy == (0.310, 0.331)


def test_white_point_resolution_round_trips():
    r = cp.WhitePointResolution(xy=(0.308, 0.325), provenance="spd_crt_like", method="spd_crt_like",
                                strength=0.5, observer="2015_2", anchor="reference",
                                spd_file="w.sp", cct=6800.0, duv=0.003, note="x")
    assert cp.WhitePointResolution.from_dict(r.as_dict()).xy == r.xy
    assert cp.WhitePointResolution.from_dict(r.as_dict()).provenance == "spd_crt_like"


# ---------------------------------------------------------------------------
# staleness with a store-supplied made date (made_override)
# ---------------------------------------------------------------------------

def test_staleness_made_override_supersedes_profile():
    # Profile says the correction is fresh, but the store records an older real date.
    p = cp.Profile.synthetic(correction_made="2026-06-01")
    v = p.correction_staleness(today=datetime.date(2026, 6, 16), made_override="2025-01-01")
    assert v.made == "2025-01-01"
    assert v.stale is True


def test_hdr_target_uses_peak_luminance():
    p = cp.Profile.synthetic()
    hdr = p.target("rec2020_pq")
    assert hdr.is_hdr is True
    assert hdr.luminance_nits == 1600.0


# ---------------------------------------------------------------------------
# SPD-correction staleness (tell, don't ask)
# ---------------------------------------------------------------------------

def test_staleness_fresh_is_not_stale():
    p = cp.Profile.synthetic(correction_made="2026-05-01")
    v = p.correction_staleness(today=datetime.date(2026, 6, 16))
    assert v.has_correction is True
    assert v.stale is False
    assert v.age_days == 46


def test_staleness_old_is_stale_and_refreshable():
    p = cp.Profile.synthetic(correction_made="2025-01-01")
    v = p.correction_staleness(today=datetime.date(2026, 6, 16))
    assert v.stale is True
    assert v.refreshable is True
    assert "old" in v.message


def test_staleness_no_correction():
    p = cp.Profile(
        meter=cp.MeterConfig(correction=cp.CorrectionInfo(file=None)),
        displays=(cp.DisplayConfig(name="d", desktoplut_monitor=0, argyll_display=1, sdr_target="t"),),
        targets={"t": cp.TargetSpec(name="t")},
    )
    v = p.correction_staleness(today=datetime.date(2026, 6, 16))
    assert v.has_correction is False
    assert v.stale is False  # nothing to be stale; it's a "no correction" tell, not a gate
    assert v.present is None and v.file is None


# ---------------------------------------------------------------------------
# correction tell consults the RESOLVED active correction (file_override), not the
# profile YAML — the store overrides the YAML (Finding 1). Existence-checked so a
# configured-but-missing correction is distinct from none-configured.
# ---------------------------------------------------------------------------

def _profile_no_yaml_correction(*, made=None, argyll=None):
    return cp.Profile(
        meter=cp.MeterConfig(correction=cp.CorrectionInfo(file=None, made=made)),
        displays=(cp.DisplayConfig(name="d", desktoplut_monitor=0, argyll_display=1, sdr_target="t"),),
        targets={"t": cp.TargetSpec(name="t")},
        paths=({"argyll": str(argyll)} if argyll else {}),
    )


def test_staleness_file_override_supersedes_empty_yaml():
    # The YAML has NO correction, but the store-resolved active correction does — the tell must
    # report has_correction=True (previously it falsely said "no correction configured").
    p = _profile_no_yaml_correction(made="2026-05-01")
    v = p.correction_staleness(today=datetime.date(2026, 6, 16),
                               made_override="2026-05-01", file_override="x.ccmx")
    assert v.has_correction is True
    assert v.file == "x.ccmx"
    assert v.present is None        # bare name, no argyll dir → presence unknowable (no false "missing")
    assert v.stale is False and v.age_days == 46


def test_staleness_explicit_none_override_is_no_correction():
    # An explicit None (the store resolved to genuinely no correction) must read as none-configured,
    # NOT fall back to the profile YAML — the sentinel default distinguishes these.
    p = cp.Profile.synthetic(correction_made="2026-05-01")  # YAML has synthetic.ccmx
    v = p.correction_staleness(today=datetime.date(2026, 6, 16), file_override=None)
    assert v.has_correction is False
    assert v.present is None


def test_staleness_configured_but_missing_on_disk(tmp_path):
    # The correction is configured AND we can check its location (argyll dir), but the file is
    # absent → a distinct "configured-but-missing" tell, not a staleness verdict.
    p = _profile_no_yaml_correction(made="2026-05-01", argyll=tmp_path)
    v = p.correction_staleness(today=datetime.date(2026, 6, 16),
                               made_override="2026-05-01", file_override="gone.ccmx")
    assert v.has_correction is True
    assert v.present is False
    assert v.stale is False
    assert "MISSING" in v.message


def test_staleness_present_on_disk_scores_normally(tmp_path):
    (tmp_path / "real.ccmx").write_text("CCMX", encoding="utf-8")
    p = _profile_no_yaml_correction(made="2025-01-01", argyll=tmp_path)
    v = p.correction_staleness(today=datetime.date(2026, 6, 16),
                               made_override="2025-01-01", file_override="real.ccmx")
    assert v.has_correction is True
    assert v.present is True
    assert v.stale is True          # old, and the file is really there → judged normally
    assert "old" in v.message


# ---------------------------------------------------------------------------
# YAML loading
# ---------------------------------------------------------------------------

_YAML = """
meter:
  model: Test Meter
  argyll_port: 2
  correction:
    file: corr.ccmx
    made: 2026-01-15
    max_age_days: 90
    spectrometer_available: true
displays:
  - name: Panel One
    desktoplut_monitor: 0
    argyll_display: 1
    primary: true
    panel: {tech: mini-LED, bit_depth: 10}
    sdr_target: srgb_g22_120
    hdr_target: null
    white_spd: white.sp
    probe_match: {display_tech: s, colorimeter_display_type: n, spectro_port: 2, display_name: PA32UCXR}
    quirks: {temperamental_channel: blue, settle_delta_de: 0.3}
targets:
  srgb_g22_120:
    colorspace: Rec.709
    transfer: {type: power, gamma: 2.2}
    white: {intent: D65, method: spd_crt_like, correction_strength: 0.5, observer: "1964_10", anchor: legacy}
    white_luminance_nits: 120
quality:
  avg_de2000: 1.2
  max_de2000: 4.0
paths:
  output: results
"""


def test_load_profile_round_trips(tmp_path: Path):
    path = tmp_path / "calibration_profile.yaml"
    path.write_text(_YAML, encoding="utf-8")
    p = cp.load_profile(path)
    assert p.meter.argyll_port == 2
    assert p.meter.correction.max_age_days == 90
    d = p.display_for(0)
    assert d.name == "Panel One"
    assert d.temperamental_channel == "B"
    assert d.sdr_target == "srgb_g22_120"
    assert d.white_spd == "white.sp"
    assert d.probe_match.display_tech == "s"
    assert d.probe_match.colorimeter_display_type == "n"
    assert d.probe_match.spectro_port == 2
    assert d.probe_match.display_name == "PA32UCXR"
    t = p.target("srgb_g22_120")
    assert t.transfer_type == "power" and t.gamma == 2.2
    assert t.white.method == "spd_crt_like"
    assert t.white.correction_strength == 0.5
    assert t.white.observer == "1964_10" and t.white.anchor == "legacy"


def test_observer_normalization_repairs_unquoted_yaml():
    # YAML 1.1 parses an unquoted `observer: 2015_2` as the int 20152 (underscore = digit
    # separator); the loader must repair it to the canonical id, not pass a bogus observer to
    # the white solver (M7). A genuinely unknown observer fails loudly.
    assert cp._normalize_observer("2015_2") == "2015_2"
    assert cp._normalize_observer(20152) == "2015_2"
    assert cp._normalize_observer(196410) == "1964_10"
    assert cp._normalize_observer(19312) == "1931_2"
    with pytest.raises(ValueError):
        cp._normalize_observer("nonsense")


def test_unquoted_observer_in_yaml_is_repaired(tmp_path: Path):
    # The live landmine: a profile edit that drops the quotes around the observer id.
    yaml = _YAML.replace('observer: "1964_10"', "observer: 1964_10")
    path = tmp_path / "calibration_profile.yaml"
    path.write_text(yaml, encoding="utf-8")
    p = cp.load_profile(path)
    assert p.target("srgb_g22_120").white.observer == "1964_10"


def test_profile_patches_block_loads(tmp_path: Path):
    # Durable per-profile run-size preference: a `patches:` block is carried verbatim as a dict
    # (the orchestrator/CLI builds PatchSizes from it). Absent block ⇒ empty dict.
    yaml = _YAML + "patches:\n  raw_ramp_steps: 33\n  volumetric_mode: cube\n  cube_size: 13\n"
    path = tmp_path / "calibration_profile.yaml"
    path.write_text(yaml, encoding="utf-8")
    p = cp.load_profile(path)
    assert p.patches == {"raw_ramp_steps": 33, "volumetric_mode": "cube", "cube_size": 13}

    plain = tmp_path / "plain.yaml"
    plain.write_text(_YAML, encoding="utf-8")
    assert cp.load_profile(plain).patches == {}
    assert p.quality.avg_de2000 == 1.2
    assert p.source_path == str(path)


def test_profile_quality_uses_canonical_threshold_defaults(tmp_path: Path):
    path = tmp_path / "calibration_profile.yaml"
    path.write_text(_YAML, encoding="utf-8")
    p = cp.load_profile(path)
    defaults = MetricThresholds()

    assert p.quality.avg_de2000 == 1.2
    assert p.quality.max_de2000 == 4.0
    assert p.quality.p95_de2000 == defaults.p95_de2000
    assert p.quality.white_de2000 == defaults.white_de2000
    assert p.quality.min_improvement == defaults.min_improvement


def test_load_profile_missing_file_raises(tmp_path: Path):
    with pytest.raises(FileNotFoundError):
        cp.load_profile(tmp_path / "nope.yaml")


def test_load_profile_no_displays_is_invalid(tmp_path: Path):
    path = tmp_path / "p.yaml"
    path.write_text("targets:\n  t: {colorspace: Rec.709}\n", encoding="utf-8")
    with pytest.raises(ValueError):
        cp.load_profile(path)


# ---------------------------------------------------------------------------
# engine builders (numpy/colour) — guarded
# ---------------------------------------------------------------------------

def test_engine_target_and_transfer():
    pytest.importorskip("numpy")
    pytest.importorskip("colour")
    p = cp.Profile.synthetic(sdr_nits=120.0)
    target = p.engine_target("srgb_g22")
    assert target.transfer == "power"
    assert target.gamma == 2.2
    assert target.peak_nits == 120.0
    assert target.white_xy == cp.D65_XY
    transfer = p.transfer_for("srgb_g22", bit_depth=8)
    assert transfer.kind == "power"
    assert transfer.bit_depth == 8

    hdr = p.engine_target("rec2020_pq")
    assert hdr.transfer == "pq"


def test_resolve_hdr_target_calibrates_to_max_sustained_not_the_profile_viewing_peak():
    # Owner 2026-06-24 (Task C): the profile's peak_luminance_nits (1600) is the VIEWING peak
    # and is NO LONGER wired into the calibration peak — that comes from the panel's measured
    # max-sustained ceiling (DesktopLUT's tonemapTargetPeak owns the viewing peak).
    from dlc.dip import DisplayInstrumentProfile

    p = cp.Profile.synthetic()  # rec2020_pq's peak_luminance_nits = 1600 is the viewing peak
    # A warm capture present → calibrate to the sustained peak (clamped to native), not 1600.
    warm = DisplayInstrumentProfile(display="d", mode="HDR", native_white_nits=1840.0,
                                    sustained_peak_nits=1700.0, eotf_undershoot=-0.06)
    tgt = p.resolve_hdr_target("rec2020_pq", dip=warm)
    assert tgt.peak_nits == 1700.0            # the measured max-sustained peak, NOT the 1600 pin
    assert tgt.provenance["peak"]["source"] == "sustained"
    assert tgt.undershoot_gain > 1.0          # the measured undershoot became a gain
    assert tgt.white_xy == cp.D65_XY          # falls back to the target's own white

    # No warm capture → native-ceiling fallback, flagged (still not the 1600 viewing pin).
    cold = DisplayInstrumentProfile(display="d", mode="HDR", native_white_nits=1840.0,
                                    eotf_undershoot=-0.06)
    tgt2 = p.resolve_hdr_target("rec2020_pq", dip=cold)
    assert tgt2.peak_nits == 1840.0
    assert tgt2.provenance["peak"]["sustained_unknown"] is True


def test_resolve_hdr_target_rejects_sdr_target():
    p = cp.Profile.synthetic()
    with pytest.raises(ValueError):
        p.resolve_hdr_target("srgb_g22")


def test_acceptance_targets_excludes_iteration_control_knobs():
    from dlc.decisions import MetricThresholds

    at = MetricThresholds().acceptance_targets()
    assert set(at) == {"avg_de2000", "p95_de2000", "max_de2000", "white_de2000"}
    # The loop-control knobs share the dataclass but are NOT acceptance criteria.
    for knob in ("min_improvement", "max_iterations", "max_lut_neighbor_delta",
                 "max_lut_monotonicity_violations"):
        assert knob not in at
    # QualityTargets (the profile's advisory bar) inherits the projection.
    assert set(cp.QualityTargets().acceptance_targets()) == set(at)


def test_target_oog_mapping_profile_key_defaults_to_vertex_and_reaches_the_engine_target():
    # Owner decision 2026-09-23: out-of-gamut targets clamp to the confirmed native gamut edges
    # ("vertex"); the legacy constant-ICtCp clip stays selectable per target for A/B / rollback.
    spec = cp._target_spec("rec2020_pq", {"colorspace": "Rec.2020", "transfer": {"type": "pq"}})
    assert spec.oog_mapping == "vertex"
    legacy = cp._target_spec("rec2020_pq", {"colorspace": "Rec.2020", "transfer": {"type": "pq"},
                                            "oog_mapping": "Chroma-Clip"})
    assert legacy.oog_mapping == "chroma-clip"
    with pytest.raises(ValueError):
        cp._target_spec("rec2020_pq", {"transfer": {"type": "pq"}, "oog_mapping": "perceptual"})
    pytest.importorskip("numpy")
    pytest.importorskip("colour")
    from dataclasses import replace
    p = cp.Profile.synthetic()
    assert p.engine_target("rec2020_pq").oog_mapping == "vertex"
    assert p.engine_target("srgb_g22").oog_mapping == "vertex"
    p.targets["rec2020_pq"] = replace(p.targets["rec2020_pq"], oog_mapping="chroma-clip")
    assert p.engine_target("rec2020_pq").oog_mapping == "chroma-clip"


# --- O-F1: panel-class schema (oled-plan-2026-10-16) -------------------------------------------------


def _display_from(panel: dict, **extra) -> "cp.DisplayConfig":
    return cp._display_config({"name": "D", "desktoplut_monitor": 0, "panel": panel, **extra})


@pytest.mark.parametrize("panel, emission, subpixel, abl", [
    ({"tech": "mini-LED IPS", "backlight_zones": 2304}, "backlight_local", "rgb", None),
    ({"tech": "IPS", "backlight_zones": 1152}, "backlight_local", "rgb", None),
    ({"tech": "White-LED IPS"}, "backlight_global", "rgb", None),
    ({"tech": "WOLED"}, "oled", "rgbw", True),
    ({"tech": "QD-OLED"}, "oled", "rgb", True),
    ({"tech": "Nova panel"}, None, None, None),          # "va" inside a word is not VA
    ({}, None, None, None),
])
def test_panel_class_inferred_when_the_profile_is_silent(panel, emission, subpixel, abl):
    d = _display_from(panel)
    pc = cp.panel_class(d)
    assert (pc["emission"], pc["subpixel"], pc["abl"]) == (emission, subpixel, abl)
    assert cp.panel_emission_class(d) == emission
    assert pc["source"]["emission"] == ("inferred" if emission else "unknown")
    assert d.is_emissive is (emission == "oled")


def test_panel_class_stated_values_win_and_are_stamped_as_profile():
    # A stated class overrides what tech implies, both ways; the stamp says it came from the profile.
    d = _display_from({"tech": "OLED", "emission": "backlight_global", "subpixel": "rgb", "abl": False})
    pc = cp.panel_class(d)
    assert pc == {"emission": "backlight_global", "subpixel": "rgb", "abl": False,
                  "source": {"emission": "profile", "subpixel": "profile", "abl": "profile"}}
    assert d.is_emissive is False and d.idle_park == "mid"
    d = _display_from({"tech": "some panel", "emission": "OLED"})       # case-insensitive
    assert d.is_emissive is True and d.idle_park == "black"
    assert cp.panel_class(d)["abl"] is True and cp.panel_class(d)["source"]["abl"] == "inferred"
    assert cp.panel_emission_class(_display_from({"emission": "backlight-local"})) == "backlight_local"


@pytest.mark.parametrize("panel", [{"emission": "plasma"}, {"subpixel": "pentile"}, {"abl": "yes"}])
def test_panel_class_refuses_an_unknown_value(panel):
    with pytest.raises(ValueError, match=r"panel\.(emission|subpixel|abl)"):
        _display_from(panel)


def test_example_profile_parses_with_the_panel_class_schema():
    example = Path(__file__).resolve().parents[1] / "calibration_profile.example.yaml"
    prof = cp.load_profile(example)
    classes = [cp.panel_emission_class(d) for d in prof.displays]
    assert classes == ["backlight_local", "backlight_global", "oled"]
    assert [d.is_emissive for d in prof.displays] == [False, False, True]
    # N9 / A2: the example no longer asks for the dead per-panel peak.
    assert "hdr_peak_nits" not in example.read_text(encoding="utf-8")
