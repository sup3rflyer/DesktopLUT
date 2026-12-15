"""The sustained HDR peak: characterize records where a held warm white ends up, and the plan seam
recommends a characterize run only when nothing has measured the panel.

2026-12-14: nothing wrote ``sustained_peak_nits``, so every HDR plan warned "the target peak rests on
no warm/sustained capture (native_ceiling) ... a characterize run grounds it", also minutes after a
characterize run. The capture comes from reads the run already takes (the noise phase holds full
white for 20 reads straight after the thermal phase): nothing is added, on any panel."""

from __future__ import annotations

import json
from pathlib import Path

import pytest

from dlc import hdr_target as ht
from dlc.calibrate import hdr_peak_grounding_warning
from dlc.characterize import (SUSTAINED_MIN_READS, CharacterizeConfig, run_characterization,
                              sustained_peak_from_hold)
from dlc.dip import DisplayInstrumentProfile
from dlc.engine.patches import Transfer
from dlc.measure_loop import Reading, SyntheticPanel

D65 = (0.3127, 0.3290)

# The held white of the 2026-12-14 HDR characterize run (PA32UCXR, i1D3; seconds since the white
# appeared, nits), read straight after the thermal phase. The same run's brief white, read five
# minutes later after the dark noise levels, was 1785.4 nits.
PA32_HOLD = [(1.63, 1770.87), (2.45, 1770.73), (3.28, 1770.51), (4.10, 1770.24), (4.93, 1770.18),
             (5.73, 1770.15), (6.56, 1770.15), (7.38, 1770.02), (8.21, 1770.00), (9.01, 1769.97),
             (9.86, 1769.80), (10.66, 1769.70), (11.49, 1769.73), (12.29, 1769.68), (13.12, 1769.61),
             (13.94, 1769.62), (14.75, 1769.65), (15.57, 1769.45), (16.37, 1769.42), (17.20, 1769.39)]


# ---------------------------------------------------------------------------- the rule
def test_the_pa32_hold_gives_a_settled_peak_just_under_the_brief_white():
    ev = sustained_peak_from_hold(PA32_HOLD, thermal_regime="convergent")
    assert ev["nits"] == pytest.approx(1769.52, abs=0.05)        # the mean of the last six reads
    assert ev["settled"] is True and ev["why"] is None
    assert ev["reads"] == 20 and ev["hold_s"] == pytest.approx(17.2)
    assert ev["first_nits"] == pytest.approx(1770.87)
    assert abs(ev["tail_change_pct"]) < 0.05
    assert 0.008 < 1.0 - ev["nits"] / 1785.377 < 0.010           # 0.9 % under the brief white


def test_a_panel_that_was_not_warm_records_no_peak_and_says_why():
    for regime, word in ((None, "skipped"), ("warming", "warming")):
        ev = sustained_peak_from_hold(PA32_HOLD, thermal_regime=regime)
        assert ev["nits"] is None and word in ev["why"]
        assert ev["tail_nits"] is not None                       # what was seen is still on record
    assert sustained_peak_from_hold(PA32_HOLD, thermal_regime="fluctuating")["nits"] is not None


def test_too_few_reads_record_no_peak():
    ev = sustained_peak_from_hold(PA32_HOLD[:SUSTAINED_MIN_READS - 1], thermal_regime="convergent")
    assert ev["nits"] is None and "reads" in ev["why"]
    assert sustained_peak_from_hold([], thermal_regime="convergent")["nits"] is None
    assert sustained_peak_from_hold(PA32_HOLD[:SUSTAINED_MIN_READS], thermal_regime="convergent")["nits"]


def test_a_limiter_that_has_finished_gives_the_limited_level():
    # An emissive panel's limiter: a bright flash that falls to its held level within a few seconds.
    hold = [(0.8 * i, 250.0 + 550.0 * (0.25 ** i)) for i in range(1, 21)]
    ev = sustained_peak_from_hold(hold, thermal_regime="convergent")
    assert ev["settled"] is True and ev["nits"] == pytest.approx(250.0, abs=0.1)
    assert ev["first_nits"] > 380.0


def test_a_hold_that_ends_while_the_light_still_falls_is_recorded_as_a_bound():
    hold = [(0.8 * i, 1000.0 * (1.0 - 0.004 * i)) for i in range(1, 21)]      # -0.4 % a read, no end in sight
    ev = sustained_peak_from_hold(hold, thermal_regime="convergent")
    assert ev["settled"] is False and ev["nits"] == pytest.approx(ev["tail_nits"])
    assert "at most" in ev["why"] and "still moving" in ev["why"]


# ---------------------------------------------------------------------------- characterize writes it
class _Clock:
    def __init__(self):
        self.t = 0.0

    def __call__(self):
        self.t += 0.4
        return self.t


def _sagging(panel, *, held_fraction: float):
    """A panel whose full white sags toward ``held_fraction`` of its flash while it stays on screen
    (a limiter / fold-back): each consecutive read of white closes 40 % of the remaining gap."""
    state = {"run": 0}

    def measure(patch):
        reading = panel(patch)
        full = patch.rgb[0] == patch.rgb[1] == patch.rgb[2] and patch.signal[0] >= 0.999
        state["run"] = state["run"] + 1 if full else 0
        if not full or reading.xyz is None:
            return reading
        gain = held_fraction + (1.0 - held_fraction) * (0.6 ** (state["run"] - 1))
        xyz = tuple(c * gain for c in reading.xyz)
        return Reading(xyz=xyz, yxy=(xyz[1], reading.yxy[1], reading.yxy[2]), ok=True)

    return measure


def _characterize(tmp_path: Path, measure, *, transfer, warmup_minutes=30.0):
    cfg = CharacterizeConfig(warmup_max_minutes=warmup_minutes, thermal_max_blocks=40)
    return run_characterization(measure=measure, transfer=transfer, config=cfg, clock=_Clock(),
                                ndjson_path=tmp_path / "characterize.ndjson")


def test_characterize_records_the_sustained_peak_from_the_reads_it_already_takes(tmp_path: Path):
    transfer = Transfer.pq(bit_depth=10)
    panel = SyntheticPanel(transfer=transfer, start_temp=1.0, cold_blue_gain=1.0, native_white_nits=1000.0)
    plain = _characterize(tmp_path / "a", panel, transfer=transfer)
    sagging = _characterize(tmp_path / "b", _sagging(panel, held_fraction=0.80), transfer=transfer)

    # A panel that holds its white: the sustained peak is the white.
    assert plain.dip.thermal_regime in ("convergent", "fluctuating")
    assert plain.dip.sustained_peak_nits == pytest.approx(plain.dip.native_white_nits, rel=0.002)
    # A panel that sags to 80 %: the sustained peak is the held level, the brief white is not.
    assert sagging.dip.sustained_peak_nits == pytest.approx(800.0, rel=0.01)
    assert sagging.dip.native_white_nits > 900.0
    assert sagging.dip.sustained_peak_evidence["settled"] is True
    assert sagging.digest["sustained_peak"]["nits"] == sagging.dip.sustained_peak_nits

    # Nothing was added to the run: the held white is the noise phase's own 1 settle read + 20 reads.
    for folder in ("a", "b"):
        rows = [json.loads(l) for l in
                (tmp_path / folder / "characterize.ndjson").read_text(encoding="utf-8").splitlines() if l]
        held = [r for r in rows if r.get("phase") == "char:noise" and r.get("label") == "noise_1.000"]
        assert len(held) == 21
    assert sagging.dip.sustained_peak_evidence["reads"] == 20

    # ... and the HDR target calibrates to it, with nothing left to warn about.
    target = ht.resolve_from_dip(sagging.dip, white_xy=D65)
    assert target.peak_nits == pytest.approx(800.0, rel=0.01)
    assert target.provenance["peak"]["source"] == "sustained"
    assert hdr_peak_grounding_warning(target.provenance["peak"], target.peak_nits) is None


def test_characterize_without_a_thermal_phase_records_no_sustained_peak(tmp_path: Path):
    transfer = Transfer.pq(bit_depth=10)
    panel = SyntheticPanel(transfer=transfer, start_temp=1.0, cold_blue_gain=1.0, native_white_nits=1000.0)
    result = _characterize(tmp_path, panel, transfer=transfer, warmup_minutes=0.0)
    assert result.dip.sustained_peak_nits is None
    assert "skipped" in result.dip.sustained_peak_evidence["why"]
    target = ht.resolve_from_dip(result.dip, white_xy=D65)
    peak = target.provenance["peak"]
    assert peak["source"] == "native_ceiling" and "skipped" in peak["capture_missing_because"]


def test_the_evidence_round_trips_and_older_records_are_written_as_before():
    old = DisplayInstrumentProfile(display="d", mode="HDR", native_white_nits=1785.4)
    assert "sustained_peak_evidence" not in old.as_dict()
    new = DisplayInstrumentProfile(display="d", mode="HDR", native_white_nits=1785.4,
                                   sustained_peak_nits=1769.5,
                                   sustained_peak_evidence={"nits": 1769.5, "settled": True, "reads": 20})
    back = DisplayInstrumentProfile.from_dict(new.as_dict())
    assert back.sustained_peak_nits == 1769.5 and back.sustained_peak_evidence["reads"] == 20


# ---------------------------------------------------------------------------- the plan seam's sentence
def test_a_characterize_run_is_recommended_only_on_a_cold_start():
    _peak, cold = ht.choose_peak_nits()
    assert cold["source"] == "cold_start_placeholder"
    assert "a characterize run grounds it" in hdr_peak_grounding_warning(cold, 1000.0)

    # The 2026-12-14 situation: a characterized panel whose record has no held-white capture.
    peak, native = ht.choose_peak_nits(native_white_nits=1785.377)
    text = hdr_peak_grounding_warning(native, peak)
    assert "characterize run grounds it" not in text
    assert "1785 nits" in text and "native_ceiling" in text and "unverified" in text
    assert "made before characterize recorded one" in text

    # The same, with the reason a newer characterize gave for recording none.
    peak, native = ht.choose_peak_nits(native_white_nits=1785.377,
                                       sustained_evidence={"why": "the thermal phase was skipped"})
    text = hdr_peak_grounding_warning(native, peak)
    assert "the thermal phase was skipped" in text and "characterize run grounds it" not in text


def test_a_settled_capture_warns_of_nothing_and_an_unsettled_one_says_so():
    peak, settled = ht.choose_peak_nits(native_white_nits=1785.4, sustained_peak_nits=1769.5,
                                        sustained_evidence={"settled": True, "why": None})
    assert peak == 1769.5 and hdr_peak_grounding_warning(settled, peak) is None
    peak, moving = ht.choose_peak_nits(
        native_white_nits=1000.0, sustained_peak_nits=930.0,
        sustained_evidence={"settled": False, "why": "white was still moving at the end of the 17 s hold"})
    assert peak == 930.0 and moving["sustained_settling"] is True and moving["sustained_unknown"] is False
    text = hdr_peak_grounding_warning(moving, peak)
    assert "had not settled" in text and "still moving" in text and "characterize run" not in text
    # A pinned peak (an installed MHC's cap, an explicit override) is nobody's warning.
    _p, pinned = ht.choose_peak_nits(native_white_nits=1785.4, pinned_peak_nits=1686.5)
    assert hdr_peak_grounding_warning(pinned, 1686.5) is None


def test_the_plan_seam_does_not_send_a_characterized_panel_back_to_characterize(tmp_path: Path):
    from test_calibrate import _inject_dip, _make

    calib = _make(tmp_path, "nativeonly", mode="HDR")
    _inject_dip(calib, native_white_nits=1785.377)                 # characterized, no held-white capture
    warnings = calib.stage_resolve_target().digest.get("hdr_target_warnings") or []
    peak_lines = [w for w in warnings if "native_ceiling" in w]
    assert len(peak_lines) == 1 and "characterize run grounds it" not in peak_lines[0]

    held = _make(tmp_path, "heldwhite", mode="HDR")
    _inject_dip(held, native_white_nits=1785.377, sustained_peak_nits=1769.5,
                sustained_peak_evidence={"nits": 1769.5, "settled": True, "reads": 20})
    digest = held.stage_resolve_target().digest
    assert digest["hdr_target"]["peak_nits"] == 1769.5
    assert not any("target peak" in w for w in (digest.get("hdr_target_warnings") or []))
