"""The measure-stage score anomaly on HDR: PQ headroom above the panel's peak is not a fault.

2026-12-14 (PA32UCXR, HDR full run): ``measure:raw`` sweeps the white ramp to signal 1.0 on purpose,
to find where the panel clips. The six patches above the 1,785-nit peak (2,360 to 10,000 nits)
measured the clip, scored up to 132 dE_ITP against the absolute PQ target, and raised a
``score_anomaly`` seam on a clean run. ``score_spike_verdict`` leaves the headroom out and judges
everything the panel can show as before.

The replay uses the run's own white ramp, frozen in ``tests/fixtures/hdr_raw_white_ramp_2026-12-14.json``;
with the run folder present it also scores the whole ``raw.ti3``."""

from __future__ import annotations

import json
from pathlib import Path
from types import SimpleNamespace

import pytest

from dlc import _pq
from dlc.calibrate import SCORE_PEAK_HEADROOM, SCORE_SPIKE_DE, score_spike_verdict

_FIX = Path(__file__).parent / "fixtures" / "hdr_raw_white_ramp_2026-12-14.json"
_RUN_NAME = "20261214_154210_387944_hdr_asus_proart_pa32ucxr"


def _find_run() -> Path:
    """The run folder is local data (never committed): beside this checkout, or, from a worktree,
    in the main checkout above it."""
    for parent in Path(__file__).resolve().parents:
        for candidate in (parent / "runs" / _RUN_NAME, parent / "DLC" / "runs" / _RUN_NAME):
            if (candidate / "measurements" / "raw.ti3").exists():
                return candidate
    return Path(__file__).resolve().parents[1] / "runs" / _RUN_NAME


_RUN = _find_run()


def _m(signal: float, de: float, rgb=None):
    return SimpleNamespace(rgb=rgb or (signal, signal, signal), de2000=de, gamut_clamped=False)


def _signal_for(nits: float) -> float:
    return _pq.oetf_norm(nits / _pq.CONTAINER_NITS)


# ---------------------------------------------------------------------------- the rule
def test_headroom_patches_above_the_peak_are_not_judged():
    in_range = [_m(_signal_for(n), 3.0) for n in (1, 10, 100, 500, 1000, 1700)]
    headroom = [_m(_signal_for(n), d) for n, d in ((3000, 60.0), (5600, 110.0), (10000, 132.0))]
    assert score_spike_verdict(in_range + headroom) is not None            # no peak given: judged
    assert score_spike_verdict(in_range + headroom, peak_nits=1785.4) is None


def test_the_headroom_margin_is_five_percent_of_the_peak():
    peak = 1000.0
    just_inside = _m(_signal_for(peak * SCORE_PEAK_HEADROOM * 0.999), SCORE_SPIKE_DE + 1)
    just_outside = _m(_signal_for(peak * SCORE_PEAK_HEADROOM * 1.01), SCORE_SPIKE_DE + 1)
    rest = [_m(_signal_for(n), 2.0) for n in (1, 10, 100, 400)]
    assert score_spike_verdict(rest + [just_outside], peak_nits=peak) is None
    verdict = score_spike_verdict(rest + [just_inside], peak_nits=peak)
    assert verdict is not None and verdict["reason"] == "single_patch_delta_e_spike"


def test_a_real_failure_below_the_peak_still_escalates():
    rest = [_m(_signal_for(n), 2.0) for n in (0.1, 1, 5, 10, 30, 100, 400, 800, 1200, 1500)]
    headroom = [_m(1.0, 132.0), _m(0.97, 111.0)]
    one = score_spike_verdict(rest + headroom + [_m(_signal_for(200), 140.0)], peak_nits=1785.4)
    assert one["reason"] == "single_patch_delta_e_spike"
    assert one["high_spike_count"] == 1 and one["above_peak_excluded"] == 2
    assert all(max(m.rgb) < 0.9 for m in one["judged"])
    two = score_spike_verdict(rest + headroom + [_m(_signal_for(200), 140.0), _m(_signal_for(50), 120.0)],
                              peak_nits=1785.4)
    assert two["reason"] == "localized_patch_delta_e_spike"


def test_a_broken_measurement_path_is_still_catastrophic():
    # A dark panel / wrong mode: every patch is far off, the headroom ones included.
    everything = [_m(s / 20.0, 150.0) for s in range(1, 21)]
    verdict = score_spike_verdict(everything, peak_nits=1785.4)
    assert verdict["reason"] == "catastrophic_delta_e_distribution"
    assert verdict["above_peak_excluded"] > 0 and verdict["judged_avg"] >= SCORE_SPIKE_DE


def test_a_saturated_patch_is_placed_by_its_brightest_channel():
    blue_in_range = _m(0.0, 120.0, rgb=(0.0, 0.0, _signal_for(1500)))
    blue_headroom = _m(0.0, 120.0, rgb=(0.0, 0.0, _signal_for(4000)))
    rest = [_m(_signal_for(n), 2.0) for n in (1, 10, 100, 400)]
    assert score_spike_verdict(rest + [blue_headroom], peak_nits=1785.4) is None
    assert score_spike_verdict(rest + [blue_in_range], peak_nits=1785.4) is not None


def test_sdr_and_an_unknown_peak_judge_every_patch():
    patches = [_m(0.2, 2.0), _m(0.5, 2.0), _m(1.0, 130.0)]
    for peak in (None, 0.0):
        verdict = score_spike_verdict(patches, peak_nits=peak)
        assert verdict["reason"] in {"single_patch_delta_e_spike", "catastrophic_delta_e_distribution"}
        assert verdict["above_peak_excluded"] == 0
    assert score_spike_verdict([_m(0.2, 2.0), _m(1.0, 99.9)]) is None


# ---------------------------------------------------------------------------- the 2026-12-14 run
def _score(samples, peak, white_xy):
    pytest.importorskip("numpy")
    pytest.importorskip("colour")
    from dlc.metrics import score_samples_hdr

    metrics, _lum = score_samples_hdr(samples, white_xy=white_xy, peak_nits=peak)
    return metrics


def test_replay_the_white_ramp_of_the_hdr_run_raises_no_anomaly():
    from dlc.mhc import Ti3Sample

    run = json.loads(_FIX.read_text(encoding="utf-8"))
    peak, white = run["peak_nits"], tuple(run["white_xy"])
    samples = [Ti3Sample((p["signal"],) * 3, tuple(p["xyz"])) for p in run["patches"]]
    metrics = _score(samples, peak, white)

    before = score_spike_verdict(metrics)                       # what the run did
    assert before is not None and before["reason"] == "localized_patch_delta_e_spike"
    assert before["high_spike_count"] == 2                      # signal 1.0 (132 dE) and 0.9697 (111 dE)
    assert sorted(round(max(m.rgb), 4) for m in metrics if m.de2000 >= SCORE_SPIKE_DE) == [0.9697, 1.0]

    assert score_spike_verdict(metrics, peak_nits=peak) is None
    # What was left out is exactly the ramp above the panel: it measured the clip (1,7xx nits), nothing else.
    left_out = [m for m in metrics
                if _pq.eotf_norm(max(m.rgb)) * _pq.CONTAINER_NITS > peak * SCORE_PEAK_HEADROOM]
    assert [round(max(m.rgb), 4) for m in left_out] == [0.8465, 0.8768, 0.9071, 0.9384, 0.9697, 1.0]
    assert all(1750.0 < m.measured_xyz[1] < 1810.0 for m in left_out)
    # Everything the panel can show was judged, and none of it is near the spike level.
    judged = [m for m in metrics if m not in left_out]
    assert len(judged) == len(metrics) - 6 and max(m.de2000 for m in judged) < 50.0


@pytest.mark.skipif(not (_RUN / "measurements" / "raw.ti3").exists(),
                    reason="the 2026-12-14 HDR run folder is not on this machine")
def test_replay_the_whole_raw_pass_of_the_hdr_run_raises_no_anomaly():
    from dlc.mhc import parse_ti3

    run = json.loads(_FIX.read_text(encoding="utf-8"))
    metrics = _score(parse_ti3(_RUN / "measurements" / "raw.ti3"), run["peak_nits"], tuple(run["white_xy"]))
    assert len(metrics) == 127
    assert score_spike_verdict(metrics)["reason"] == "localized_patch_delta_e_spike"
    assert score_spike_verdict(metrics, peak_nits=run["peak_nits"]) is None
    # The re-pinned peak the later stages used (the MHC's calibrated top) gives the same answer.
    assert score_spike_verdict(metrics, peak_nits=1686.4682) is None
