"""Two read-policy rules that cost time without changing what a viewer sees (2026-12-15).

PA32UCXR, 2026-12-14, the HDR full run (5 h 06) and the SDR one (4 h 33), from their own records
(``python -m dlc.run_timing <run>``):

* **The dark read floor off the neutral axis.** 186 of the 202 dark second reads of the HDR
  post-MHC pass (20.9 min of 114) and 119 of 131 of the SDR one (12.8 min) were on near-neutral
  patches that are not greys. The floor's product, a level's chromaticity spread, is kept for grey
  levels only, and the second read moved the adopted value by 0.07 % in light at the median, 0.55 %
  at most: a twentieth of a just-visible step. The floor is now taken on the neutral axis.
* **The luminance-jump dwell.** 835 presentations of the HDR run and 695 of the SDR one waited a
  fixed 1.0 s after a sharp drop. The characterize run of the same day stepped from full white to a
  dark grey and its first read sat 0.11 % (HDR) and 0.05 % (SDR) from the settled ones. Characterize
  now records that step in light; where it bounds the residue under 2 % of the patch about to be
  read, the presentation keeps 0.3 s (the dwell the step was measured at, less the run's own):
  9.5 min of the HDR run and 7.7 min of the SDR one, once a characterize has recorded the step.
"""

from __future__ import annotations

from pathlib import Path

import pytest

from dlc.characterize import CharacterizeConfig, run_characterization
from dlc.dip import DisplayInstrumentProfile, NoiseBand
from dlc.engine.patches import Transfer, to_signal
from dlc.measure_loop import (MeasureLoopConfig, MeasurePatch, Reading, SyntheticPanel, _Loop, _NdjsonWriter,
                              read_noise_sidecar, run_measure_loop)
from dlc.run_timing import run_report

SDR = Transfer.power(gamma=2.2, peak_nits=120.0, bit_depth=10)


def _patch(label, cv, seq=0, **kw) -> MeasurePatch:
    return MeasurePatch(label=label, rgb=cv, signal=to_signal([cv], SDR)[0], seq=seq, **kw)


def _loop(panel, cfg, dip=None) -> _Loop:
    return _Loop(patches=[], transfer=SDR, measure=panel, config=cfg, ndjson=_NdjsonWriter(None),
                 events=None, dip=dip)


class _Steady:
    """A panel that reads the same dim, plausible XYZ every time, and counts its reads per label."""

    def __init__(self, xyz=(0.75, 0.80, 0.88)):
        self.xyz, self.reads = xyz, {}

    def __call__(self, patch):
        self.reads[patch.label] = self.reads.get(patch.label, 0) + 1
        return Reading(xyz=self.xyz, yxy=(self.xyz[1], 0.31, 0.33), ok=True)


GREY = _patch("grey", (102, 102, 102))            # ~0.75 nit, on the axis
TUBE = _patch("tube", (112, 102, 102), 1)         # the same level, a little red: near neutral, not a grey


# ---------------------------------------------------------------------------------------------
# the dark read floor
# ---------------------------------------------------------------------------------------------

def test_the_dark_floor_is_taken_on_the_neutral_axis():
    panel = _Steady()
    loop = _loop(panel, MeasureLoopConfig(dark_min_reads=3))
    assert loop._is_near_neutral(TUBE)                                   # still near neutral ...
    assert loop._read_floor_for(GREY) == 3 and loop._dark_floor_binds(GREY)
    assert loop._read_floor_for(TUBE) == 1 and not loop._dark_floor_binds(TUBE)   # ... but not floored
    grey = loop.measure_patch(GREY, phase="main")
    tube = loop.measure_patch(TUBE, phase="main")
    assert (grey.reads_taken, tube.reads_taken) == (2, 1)                # two agreeing reads; one read
    assert grey.chroma_sigma is not None and tube.chroma_sigma is None
    assert panel.reads == {"grey": 2, "tube": 1}


def test_the_old_scope_is_one_switch_away():
    loop = _loop(_Steady(), MeasureLoopConfig(dark_min_reads=3, dark_floor_off_axis=True))
    assert loop._read_floor_for(TUBE) == 3 and loop._dark_floor_binds(TUBE)
    assert loop.measure_patch(TUBE, phase="main").reads_taken == 2


def test_measured_noise_and_a_callers_count_still_raise_the_reads_off_the_axis():
    # The DIP's own read target is not the floor: a level it measured noisy is averaged wherever it is.
    noisy = DisplayInstrumentProfile(display="x", noise_model=[NoiseBand(nits=0.8, sigma_de=0.5, reads=20)])
    loop = _loop(_Steady(), MeasureLoopConfig(dark_min_reads=3, read_tolerance_de=0.25), dip=noisy)
    assert loop.measure_patch(TUBE, phase="main").reads_taken == 4       # (0.5 / 0.25)^2
    # ... and a patch file's own read count binds as before.
    loop = _loop(_Steady(), MeasureLoopConfig(dark_min_reads=3))
    asked = _patch("tube-3", (112, 102, 102), 2, min_reads=3)
    assert loop._read_floor_for(asked) == 3
    assert loop.measure_patch(asked, phase="main").reads_taken == 3


def test_what_the_floor_is_for_is_unchanged(tmp_path: Path):
    """The noise sidecar (the dark-trust input) holds the same levels with the same numbers whether
    the floor also covers the off-axis patches or not; only the off-axis reads go."""
    greys = [(c, c, c) for c in (30, 60, 102, 512, 900)]         # three under 1 nit, two bright
    tubes = [(c + 10, c, c) for c in (30, 60, 102)] + [(c, c + 10, c) for c in (30, 60, 102)]

    def run(off_axis: bool, name: str):
        panel = SyntheticPanel(transfer=SDR, start_temp=1.0, cold_blue_gain=1.0, noise=0.002)
        ti3 = tmp_path / f"{name}.ti3"
        result = run_measure_loop(
            patches=greys + tubes, transfer=SDR, measure=panel, ti3_path=ti3,
            config=MeasureLoopConfig(dark_min_reads=3, dark_floor_off_axis=off_axis, preheat="never",
                                     neutral_interval=0))
        return result, read_noise_sidecar(ti3)

    before, sidecar_before = run(True, "before")
    after, sidecar_after = run(False, "after")
    assert sidecar_after == sidecar_before          # the greys come first: the same reads in both runs
    assert len(sidecar_after) == 3                                      # the three dark greys
    assert before.digest["total_reads"] - after.digest["total_reads"] == len(tubes)
    assert after.digest["patch_count"] == before.digest["patch_count"] == len(greys) + len(tubes)


# ---------------------------------------------------------------------------------------------
# the jump dwell
# ---------------------------------------------------------------------------------------------

class _Bumps:
    def __init__(self):
        self.panel = SyntheticPanel(transfer=SDR, start_temp=1.0, cold_blue_gain=1.0)
        self.seen: dict[str, float] = {}

    def __call__(self, patch):
        self.seen[patch.label] = patch.settle_bump_s
        return self.panel(patch)


def _dip(**step) -> DisplayInstrumentProfile:
    return DisplayInstrumentProfile(display="x", settle_first_read=({"dark": step} if step else None))


PA_HDR_STEP = {"rel_y": -0.0011, "from_nits": 1783.8, "to_nits": 0.0624}     # 2026-12-14, as measured
WHITE = _patch("white", (1023, 1023, 1023))
WHITE2 = _patch("white2", (1020, 1020, 1020), 2)
DIM = _patch("dim", (30, 30, 30), 1)              # ~0.05 nit
BLACKISH = _patch("blackish", (5, 5, 5), 3)       # ~0.001 nit


def _bumps(dip, cfg=None):
    rec = _Bumps()
    loop = _loop(rec, cfg or MeasureLoopConfig(), dip=dip)
    for patch in (WHITE, DIM, WHITE2, BLACKISH):
        loop.measure_patch(patch, phase="main")
    return rec.seen, loop


def test_without_a_measured_dark_step_the_drop_waits_as_before():
    for dip in (None, _dip(), DisplayInstrumentProfile(display="x", settle_by_level={"dark": 0.0})):
        seen, loop = _bumps(dip)
        assert (seen["dim"], seen["blackish"]) == (1.0, 1.0)
        assert (loop.jump_settles, loop.jump_settles_clean) == (2, 0)


def test_a_clean_measured_step_keeps_the_clean_dwell_where_its_residue_cannot_be_seen():
    dip = _dip(**PA_HDR_STEP)
    assert dip.dark_step_residual_nits() == pytest.approx(0.0011 * 0.0624)       # 0.00007 nit
    seen, loop = _bumps(dip)
    assert seen["dim"] == 0.3                    # 0.00007 nit on a 0.05-nit patch: 0.14 %
    assert seen["blackish"] == 1.0               # on a 0.001-nit patch it is 7 %: the full dwell
    assert seen["white"] == seen["white2"] == 0.0
    assert (loop.jump_settles, loop.jump_settles_clean) == (2, 1)


def test_a_step_that_left_light_behind_keeps_the_full_dwell_where_it_matters():
    glow = _dip(rel_y=0.20, from_nits=600.0, to_nits=0.06)       # the first dark read sat 20 % high
    seen, _ = _bumps(glow)
    assert seen["dim"] == 1.0                    # 0.012 nit on 0.05 nit: plainly visible
    mid = _patch("mid", (130, 130, 130), 4)      # ~1.3 nit: the same residue is under 1 % there
    rec = _Bumps()
    loop = _loop(rec, MeasureLoopConfig(), dip=glow)
    loop.measure_patch(WHITE, phase="main")
    loop.measure_patch(mid, phase="main")
    assert rec.seen["mid"] == 0.3


def test_a_step_shallower_than_the_rule_says_nothing():
    shallow = _dip(rel_y=0.0, from_nits=0.4, to_nits=0.06)       # a 7:1 step; the rule fires at 8:1
    assert shallow.dark_step_residual_nits(min_step_ratio=8.0) is None
    seen, _ = _bumps(shallow)
    assert seen["dim"] == 1.0
    # ... and the knobs: a tolerance of zero, or a clean dwell no shorter than the full one, change nothing
    for cfg in (MeasureLoopConfig(jump_settle_clean_rel=0.0), MeasureLoopConfig(jump_settle_clean_s=1.0)):
        seen, loop = _bumps(_dip(**PA_HDR_STEP), cfg)
        assert seen["dim"] == 1.0 and loop.jump_settles_clean == 0


def test_the_digest_says_so_only_when_a_dwell_was_shortened(tmp_path: Path):
    patches = [(1023,) * 3, (30,) * 3, (1000,) * 3, (40,) * 3]

    def digest(dip):
        panel = SyntheticPanel(transfer=SDR, start_temp=1.0, cold_blue_gain=1.0)
        return run_measure_loop(patches=patches, transfer=SDR, measure=panel, dip=dip,
                                config=MeasureLoopConfig(preheat="never", neutral_interval=0)).digest

    plain, clean = digest(None), digest(_dip(**PA_HDR_STEP))
    assert "jump_settles_clean" not in plain
    assert clean["jump_settles_clean"] == clean["jump_settles"] == plain["jump_settles"] >= 2


# ---------------------------------------------------------------------------------------------
# characterize records the step in light
# ---------------------------------------------------------------------------------------------

class _Clock:
    def __init__(self):
        self.t = 0.0

    def __call__(self):
        self.t += 0.4
        return self.t


def _characterize(measure, transfer):
    cfg = CharacterizeConfig(warmup_max_minutes=0.0)
    return run_characterization(measure=measure, transfer=transfer, config=cfg, clock=_Clock())


def _afterglow(panel, extra: float):
    """A panel whose first read of the dark settle level still carries ``extra`` of the white before it."""
    state = {"first": True}

    def measure(patch):
        reading = panel(patch)
        if patch.label == "settle_dark" and state["first"]:
            state["first"] = False
            x, y, z = (c * (1.0 + extra) for c in reading.xyz)
            return Reading(xyz=(x, y, z), yxy=(y, reading.yxy[1], reading.yxy[2]), ok=True)
        return reading

    return measure


def test_characterize_records_the_first_read_after_each_step_in_light():
    transfer = Transfer.pq(bit_depth=10)
    panel = SyntheticPanel(transfer=transfer, start_temp=1.0, cold_blue_gain=1.0, native_white_nits=1000.0)
    clean = _characterize(panel, transfer).dip
    dark = clean.settle_first_read["dark"]
    assert dark["rel_y"] == pytest.approx(0.0, abs=1e-6)
    assert dark["from_nits"] == pytest.approx(1000.0, rel=1e-3) and 0.0 < dark["to_nits"] < 1.0
    assert set(clean.settle_first_read) == {"bright", "dark"}
    assert clean.dark_step_residual_nits(min_step_ratio=8.0) == pytest.approx(0.0, abs=1e-6)

    # The ΔE settle test is anchored to white: a first dark read that sits 8 % high is "settled at
    # once" to it, exactly like the clean one. The step in light tells them apart.
    glowing = _characterize(_afterglow(panel, 0.08), transfer).dip
    assert glowing.settle_by_level["dark"] == clean.settle_by_level["dark"]
    step = glowing.settle_first_read["dark"]
    assert step["rel_y"] == pytest.approx(0.08, abs=1e-3)
    assert glowing.dark_step_residual_nits() == pytest.approx(0.08 * step["to_nits"], rel=0.02)


def test_the_dip_keeps_the_step_and_an_older_record_is_written_as_before():
    dip = _dip(**PA_HDR_STEP)
    again = DisplayInstrumentProfile.from_dict(dip.as_dict())
    assert again.settle_first_read == {"dark": PA_HDR_STEP}
    old = DisplayInstrumentProfile(display="x")
    assert "settle_first_read" not in old.as_dict()
    assert DisplayInstrumentProfile.from_dict(old.as_dict()).settle_first_read is None
    # a record that does not hold the three numbers is no record
    broken = {**old.as_dict(), "settle_first_read": {"dark": {"rel_y": "n/a"}, "bright": 3}}
    assert DisplayInstrumentProfile.from_dict(broken).settle_first_read is None


# ---------------------------------------------------------------------------------------------
# the runs the numbers above come from (local data, never committed: skipped when absent)
# ---------------------------------------------------------------------------------------------

def _find_run(name: str) -> Path:
    for parent in Path(__file__).resolve().parents:
        for candidate in (parent / "runs" / name, parent / "DLC" / "runs" / name):
            if (candidate / "events.jsonl").exists():
                return candidate
    return Path(__file__).resolve().parents[1] / "runs" / name


@pytest.mark.parametrize("name, total_min, off_axis_reads, off_axis_min, jump_presentations, jump_over_min", [
    ("20261214_154210_387944_hdr_asus_proart_pa32ucxr", 306.4, 186, 20.9, 835, 9.5),
    ("20261214_205918_885371_sdr_asus_proart_pa32ucxr", 273.3, 119, 12.8, 695, 7.7),
])
def test_what_the_two_rules_cost_in_the_recorded_runs(name, total_min, off_axis_reads, off_axis_min,
                                                      jump_presentations, jump_over_min):
    run = _find_run(name)
    if not (run / "events.jsonl").exists():
        pytest.skip(f"run folder {name} is not on this machine")
    # 0.00007 nit: the dark step both characterize runs of that day measured (|rel_y| x to_nits)
    report = run_report(run, dark_step_residual_nits=0.00007)
    assert report["profile"]["total_minutes"] == pytest.approx(total_min, abs=0.1)
    sessions = report["sessions"]
    assert sessions["post_mhc"]["dark_floor_off_axis"]["reads"] == off_axis_reads
    assert sum(s["dark_floor_off_axis"]["reads"] for s in sessions.values()) == off_axis_reads
    assert report["policy_cost"]["dark_floor_off_axis_minutes"] == pytest.approx(off_axis_min, abs=0.1)
    assert sum(s["jump_settle"]["presentations"] for s in sessions.values()) == jump_presentations
    assert report["policy_cost"]["jump_settle_minutes_over_clean_dwell"] == pytest.approx(jump_over_min, abs=0.1)
