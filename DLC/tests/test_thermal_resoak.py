"""The thermal preheat's soak rules: a warm panel is not soaked into a saw-tooth.

2026-12-14 (PA32UCXR, HDR full run): the preheat of ``refine-mhc-cube`` (28 patches, straight after a
30-minute raw pass) read ``in-band`` at block 3, then soaked at k = 1.6 at blocks 5, 8, 11, 14, 21 and
30 and ran 43 blocks = 29.25 min. Each soak fired on "R rising" by 0.003-0.005 while the reference's
light fell: a COOLING panel, read through a peak-normalised balance whose peak the MHC had moved from
red to blue. Three of the re-soaks fired at k = 1.294, on probes still carrying the previous soak, and
every soak pushed the budget out to the 60-block backstop.

``tests/fixtures/thermal_resoak_hdr_2026-12-14.json`` holds the 43 recorded blocks (``events.jsonl``)
and the reference's R balance per block rebuilt from them: exact through block 21 (while R is the
recorded active channel its ``gross`` gives each block's step and its ``net`` the sign), a straight
line to the recorded first-to-last drift after that. A panel that plays this back makes the controller
of the run (git 1af24f7) soak at 5, 8, 11, 14 and 21, as recorded (checked when the fixture was built;
``_legacy_soak_blocks`` below is that controller's trigger and repeats the check here)."""

from __future__ import annotations

import json
from pathlib import Path

import pytest

from dlc.drift import CHANNELS, balance_share, normalized_channels, xyz_to_linear_srgb
from dlc.engine.patches import Transfer
from dlc.measure_loop import (MeasureLoopConfig, Reading, SyntheticPanel, _Loop, _NdjsonWriter, _SESSION_THERMAL,
                              SESSION_WARM_GAP_S, run_measure_loop, session_known_warm, session_thermal_note)
from dlc.thermal import ThermalConfig, ThermalController, _slope_stats, net_over_gross

_FIX = Path(__file__).parent / "fixtures" / "thermal_resoak_hdr_2026-12-14.json"
PQ = Transfer.pq(10)
REF_NITS = PQ.cv_to_nits(round(0.5 * PQ.max_cv))
CONTENT = [(PQ.nits_to_cv(n),) * 3 for n in (1.0, 5.0, 20.0, 80.0, 300.0, 1000.0)]


@pytest.fixture(scope="module")
def run():
    return json.loads(_FIX.read_text(encoding="utf-8"))


def _xyz(r: float, g: float, b: float, nits: float) -> tuple[float, float, float]:
    x = 0.4124 * r + 0.3576 * g + 0.1805 * b
    y = 0.2126 * r + 0.7152 * g + 0.0722 * b
    z = 0.0193 * r + 0.1192 * g + 0.9505 * b
    return (x * nits / y, nits, z * nits / y)


class _Playback:
    """The recorded reference, block by block: blue is the peak (the state after the MHC), green is
    fixed, red follows the rebuilt trajectory, the light follows the recorded ``ref_nits``. The load
    reads return a constant: the controller discards them."""

    def __init__(self, run: dict):
        self.blocks = run["blocks"]
        self.per_block = run["ref_reads"]
        self.ref_reads = 0

    def balance(self, block_index: int) -> tuple[float, float, float]:
        return (0.975 + self.blocks[block_index]["r"], 0.985, 1.0)

    def __call__(self, patch):
        if patch.role != "neutral_ref":
            return Reading(xyz=(50.0, 50.0, 50.0), yxy=(50.0, 0.3127, 0.329), ok=True)
        i = min(self.ref_reads // self.per_block, len(self.blocks) - 1)
        self.ref_reads += 1
        xyz = _xyz(*self.balance(i), self.blocks[i]["ref_nits"])
        return Reading(xyz=xyz, yxy=(xyz[1], 0.3127, 0.329), ok=True)


class _Clock:
    def __init__(self):
        self.t = 0.0

    def __call__(self):
        self.t += 1.0
        return self.t


def _controller(measure, *, balance_noise=0.001, cold_channel=None, **cfg):
    blocks: list[dict] = []
    ctrl = ThermalController(measure=measure, transfer=PQ, content=CONTENT, ref_nits=REF_NITS,
                             balance_noise=balance_noise, config=ThermalConfig(**cfg), clock=_Clock(),
                             emit=blocks.append, cold_channel=cold_channel)
    return ctrl.run(), blocks


def _soaks(blocks: list[dict]) -> list[int]:
    return [b["block"] for b in blocks if b["state"] == "soak"]


def _legacy_soak_blocks(balances, *, sigma=0.001, k_start=1.6, k_decay=0.7, window=5, slope_z=2.0,
                        debounce=2, cooldown=3) -> list[int]:
    """The soak trigger of the controller the run used: the biggest mover of the last five blocks
    (soak and glide blocks included), peak-normalised, rising and distinguishable from noise."""
    history: list[dict] = []
    soaks: list[int] = []
    did_soak, since, streak = False, cooldown, 0
    for block, bal in enumerate(balances, 1):
        history.append(bal)
        since += 1
        win = history[-window:]
        warm = False
        if len(win) >= 2:
            active = max(CHANNELS, key=lambda ch: net_over_gross([b[ch] for b in win])[1])
            _, _, z, disp = _slope_stats([b[active] for b in win], sigma)
            warm = z >= slope_z and disp > 0.0
        streak = streak + 1 if warm else 0
        if warm and streak >= debounce and (not did_soak or since >= cooldown):
            soaks.append(block)
            did_soak, since = True, 0
    return soaks


# ---------------------------------------------------------------------------- the record
def test_the_recorded_preheat_is_the_saw_tooth(run):
    blocks = run["blocks"]
    soaks = [b for b in blocks if b["state"] == "soak"]
    assert [b["block"] for b in soaks] == [5, 8, 11, 14, 21, 30]
    assert len(blocks) == run["recorded"]["blocks"] == 43
    assert run["recorded"]["warmup_minutes"] == pytest.approx(29.25, abs=0.01)
    assert run["recorded"]["budget_blocks"] == 60                      # every soak pushed it to the backstop
    assert [b["k"] for b in soaks] == [1.0, 1.294, 1.294, 1.294, 1.071, 1.035]   # four fired mid-glide
    assert all(b["active"] == "R" and 0.003 <= b["net"] <= 0.0055 for b in soaks)
    assert blocks[2]["state"].startswith("in-band")                    # it had read settled at block 3
    light = [b["ref_nits"] for b in blocks]
    assert light[0] - light[-1] > 0.3 and max(light) - min(light) < 0.6    # the light only fell, by 0.5 %


def test_the_rebuilt_trajectory_reproduces_the_recorded_soaks_under_the_old_trigger(run):
    panel = _Playback(run)
    balances = [normalized_channels(_xyz(*panel.balance(i), b["ref_nits"])) for i, b in enumerate(run["blocks"])]
    # Exact through block 21, and the old trigger soaks there exactly where the run did.
    assert run["r_exact_through_block"] == 21
    assert [b for b in _legacy_soak_blocks(balances) if b <= 21] == [5, 8, 11, 14, 21]


# ---------------------------------------------------------------------------- the replay
def test_replay_with_the_dips_cold_channel_no_heat_is_injected(run):
    """The measure loop passes the DIP's cold channel (B on this panel in HDR). Red gaining on blue is
    blue LOSING share: cooling. No soak; the settled-panel budget ends the preheat at 12 blocks."""
    result, blocks = _controller(_Playback(run), cold_channel=run["cold_channel"], k_start=1.6)
    assert _soaks(blocks) == []
    assert all(b["k"] == 1.0 for b in blocks)
    assert result.blocks == 12 and result.digest["budget_blocks"] == 12 and result.digest["soaks"] == 0
    assert result.digest["warm_anchor"] == {"channel": "B", "sign": 1, "source": "cold_channel"}
    assert not result.compromised
    # 12 blocks at the recorded 40.8 s a block: 8.2 min instead of 29.25.
    seconds = run["recorded"]["warmup_minutes"] * 60.0 / run["recorded"]["blocks"]
    assert result.blocks * seconds / 60.0 == pytest.approx(8.16, abs=0.05)


def test_replay_without_a_cold_channel_soaks_once_per_piece_of_operating_load_evidence(run):
    """No DIP: the direction cannot be known, so the first soak still fires at block 5. What cannot
    happen any more is a re-soak on probes taken during the glide."""
    result, blocks = _controller(_Playback(run), k_start=1.6)
    soaks = _soaks(blocks)
    assert soaks[0] == 5 and len(soaks) <= 2
    by_block = {b["block"]: b for b in blocks}
    for s in soaks:
        assert abs(by_block[s]["k"] - 1.0) < 0.05              # decided on a block that ran at operating load
    assert all(b - a >= 11 for a, b in zip(soaks, soaks[1:]))  # one soak, its glide, then fresh evidence
    assert result.digest["last_soak_k"] <= 1.6
    if len(soaks) == 2:
        assert by_block[soaks[1] + 1]["k"] < 1.6               # scaled to what is left of the warm-in
    assert result.blocks < run["recorded"]["blocks"]


def test_replay_with_the_run_knowing_the_panel_is_warm_no_heat_is_injected(run):
    result, blocks = _controller(_Playback(run), k_start=1.6, allow_soak=False)
    assert _soaks(blocks) == [] and result.blocks == 12 and result.digest["soak_allowed"] is False


# ---------------------------------------------------------------------------- the rules
def test_the_share_of_a_channel_does_not_depend_on_which_channel_is_the_peak():
    red_peak = {"R": 1.0, "G": 0.97, "B": 0.9990}
    blue_peak = {ch: v * 0.998 for ch, v in red_peak.items()}    # the same balance, scaled
    assert balance_share(red_peak, "B") == pytest.approx(balance_share(blue_peak, "B"), abs=1e-12)
    # Blue loses 0.2 % to red. Peak-normalised, that is "B fell" under a red peak and "R rose" under a
    # blue one; the share of blue falls in both.
    before = normalized_channels(_xyz(0.9990, 0.97, 1.0, 90.0))
    after = normalized_channels(_xyz(1.0010, 0.97, 1.0, 90.0))
    assert before["B"] == 1.0 and after["R"] == 1.0              # the peak changed hands
    assert balance_share(after, "B") < balance_share(before, "B")
    assert balance_share(after, "R") > balance_share(before, "R")


def _cooling_blue_peak(step: float):
    """A panel coming down from a hotter state: blue (the cold channel, here the peak) loses ground to
    red by ``step`` a block. Peak-normalised that reads as red RISING."""
    state = {"reads": 0}

    def measure(patch):
        if patch.role != "neutral_ref":
            return Reading(xyz=(50.0, 50.0, 50.0), yxy=(50.0, 0.3127, 0.329), ok=True)
        block = state["reads"] // 3
        state["reads"] += 1
        xyz = _xyz(0.96 + step * block, 0.985, 1.0, REF_NITS)
        return Reading(xyz=xyz, yxy=(xyz[1], 0.3127, 0.329), ok=True)

    return measure


def test_a_cooling_panel_is_not_soaked_when_the_cold_channel_is_known():
    result, blocks = _controller(_cooling_blue_peak(0.0012), cold_channel="B", k_start=1.6)
    assert _soaks(blocks) == [] and not result.converged
    assert result.digest["drift_direction"] == "cooling"
    assert any("COOLING direction" in f and "no heat" in f for f in result.flags)
    # Without the anchor the same panel is taken for a warm-in (the old reading of it).
    _result, unanchored = _controller(_cooling_blue_peak(0.0012), k_start=1.6)
    assert _soaks(unanchored)


def test_a_move_below_the_drift_threshold_does_not_soak():
    # 0.0006 a block is 0.0024 over the five-block window: z = 7.6 on the 0.001 sigma floor's slope SE,
    # so it is "directional", but under the 0.003 drift threshold: not a warm-in worth heat.
    state = {"reads": 0}

    def measure(patch):
        if patch.role != "neutral_ref":
            return Reading(xyz=(50.0, 50.0, 50.0), yxy=(50.0, 0.3127, 0.329), ok=True)
        block = state["reads"] // 3
        state["reads"] += 1
        xyz = _xyz(1.0, 0.985, 0.95 + 0.0006 * block, REF_NITS)       # blue RISING: the warm-in direction
        return Reading(xyz=xyz, yxy=(xyz[1], 0.3127, 0.329), ok=True)

    result, blocks = _controller(measure, cold_channel="B", k_start=1.6)
    assert _soaks(blocks) == []
    assert result.digest["budget_blocks"] == 12                    # and no warm-in budget was earned


def test_a_cold_panel_is_still_soaked_and_every_resoak_rests_on_operating_load_evidence():
    transfer = Transfer.power(gamma=2.2, peak_nits=120.0)
    panel = SyntheticPanel(transfer=transfer, white_nits=120.0, cold_blue_gain=0.80, load_thermal=True,
                           thermal_rate=0.005, start_temp=0.0)
    max_cv = transfer.max_cv
    content = [(round(f * max_cv),) * 3 for f in (0.3, 0.5, 0.7, 0.9)]
    blocks: list[dict] = []
    ctrl = ThermalController(measure=panel, transfer=transfer, content=content, ref_nits=60.0,
                             balance_noise=0.0008, clock=_Clock(), emit=blocks.append,
                             config=ThermalConfig(load_reads_per_block=8, max_blocks=240))
    result = ctrl.run()
    soaks = _soaks(blocks)
    assert result.converged and result.active_channel == "B" and len(soaks) >= 2
    by_block = {b["block"]: b for b in blocks}
    assert all(abs(by_block[s]["k"] - 1.0) < 0.05 for s in soaks)   # decided at operating load
    scales = [by_block[s + 1]["k"] for s in soaks]                 # the k each soak drove
    assert scales[0] == 1.6 and all(1.05 <= k <= 1.6 for k in scales)
    assert scales == sorted(scales, reverse=True) and scales[-1] < 1.4   # heat tapers as the warm-in closes
    # Between two soaks: the glide of the first, then operating-load probes. Never the old three blocks.
    assert all(b - a >= 8 for a, b in zip(soaks, soaks[1:]))
    assert result.final_k < 1.05
    assert result.digest["warm_anchor"]["source"] == "first_soak"
    assert result.digest["warm_anchor"]["channel"] == "B" and result.digest["soaks"] == len(soaks)


def test_soak_not_allowed_holds_the_load_on_a_cold_panel():
    transfer = Transfer.power(gamma=2.2, peak_nits=120.0)
    panel = SyntheticPanel(transfer=transfer, white_nits=120.0, cold_blue_gain=0.85, load_thermal=True,
                           thermal_rate=0.06, start_temp=0.0)
    content = [(round(f * transfer.max_cv),) * 3 for f in (0.3, 0.5, 0.7, 0.9)]
    blocks: list[dict] = []
    ThermalController(measure=panel, transfer=transfer, content=content, ref_nits=60.0, balance_noise=0.0008,
                      clock=_Clock(), emit=blocks.append,
                      config=ThermalConfig(load_reads_per_block=8, allow_soak=False)).run()
    assert _soaks(blocks) == [] and all(b["k"] == 1.0 for b in blocks)


# ---------------------------------------------------------------------------- the cold channel at the peak
# Red-team 2026-12-15: with the cold channel AT the peak of the peak-normalised balance (blue after the
# MHC: 1.0 by construction) a warm-in shows only as the other two channels FALLING. The balance rule
# still asked for a RISING mover, so a cold panel whose DIP names its cold channel got no heat at all
# and left the preheat unconverged at the 12-block settled-panel budget.
_SRGB_TO_XYZ = ((0.4124, 0.3576, 0.1805), (0.2126, 0.7152, 0.0722), (0.0193, 0.1192, 0.9505))


def _cold_panel_run(rg: float, *, cold_channel=None):
    """The cold synthetic panel (blue is its cold channel: 0.80 of its warm level at the start) read
    through a pipeline state that takes ``rg`` off red and green, as a profile's matrix does to the
    reference. Returns ``(result, blocks, peaks, panel)``; ``peaks`` is the peak channel of each
    reference read."""
    transfer = Transfer.power(gamma=2.2, peak_nits=120.0)
    panel = SyntheticPanel(transfer=transfer, white_nits=120.0, cold_blue_gain=0.80, load_thermal=True,
                           thermal_rate=0.005, start_temp=0.0)
    peaks: list[str] = []

    def measure(patch):
        lin = xyz_to_linear_srgb(panel(patch).xyz)
        rgb = (lin[0] * rg, lin[1] * rg, lin[2])
        xyz = tuple(sum(row[j] * rgb[j] for j in range(3)) for row in _SRGB_TO_XYZ)
        if patch.role == "neutral_ref":
            balance = normalized_channels(xyz)
            peaks.append(max(CHANNELS, key=lambda ch: balance[ch]))
        return Reading(xyz=xyz, yxy=(xyz[1], 0.3127, 0.329), ok=True)

    content = [(round(f * transfer.max_cv),) * 3 for f in (0.3, 0.5, 0.7, 0.9)]
    blocks: list[dict] = []
    ctrl = ThermalController(measure=measure, transfer=transfer, content=content, ref_nits=60.0,
                             balance_noise=0.0008, clock=_Clock(), emit=blocks.append, cold_channel=cold_channel,
                             config=ThermalConfig(load_reads_per_block=8, max_blocks=240))
    return ctrl.run(), blocks, peaks, panel


def test_a_cold_panel_whose_cold_channel_is_the_peak_is_soaked_and_converges():
    result, blocks, peaks, panel = _cold_panel_run(0.70, cold_channel="B")
    assert set(peaks) == {"B"}                                     # blue is 1.0 in every reference read
    soaks = _soaks(blocks)
    assert len(soaks) >= 2 and result.converged and result.regime == "convergent"
    by_block = {b["block"]: b for b in blocks}
    assert all(abs(by_block[s]["k"] - 1.0) < 0.05 for s in soaks)   # each decided at operating load
    scales = [by_block[s + 1]["k"] for s in soaks]
    assert scales[0] == 1.6 and all(1.05 <= k <= 1.6 for k in scales)
    # The re-soak is scaled by a RATE (the mover falls here, so its slope is negative): heat tapers.
    assert scales == sorted(scales, reverse=True) and scales[-1] < 1.4
    assert result.final_k < 1.05 and result.digest["soaks"] == len(soaks)
    assert result.digest["warm_anchor"] == {"channel": "B", "sign": 1, "source": "cold_channel"}
    assert result.digest["drift_direction"] is None and not result.flags
    # It lands where the same panel lands when blue is below the peak (the case that always worked).
    _plain, plain_blocks, plain_peaks, plain_panel = _cold_panel_run(1.0, cold_channel="B")
    assert "B" not in plain_peaks and len(_soaks(plain_blocks)) == len(soaks)
    assert panel.temp == pytest.approx(plain_panel.temp, abs=0.02) and panel.temp > 0.3


def test_a_cold_channel_that_becomes_the_peak_during_the_warm_in_keeps_being_soaked():
    result, blocks, peaks, _panel = _cold_panel_run(0.84, cold_channel="B")
    assert peaks[0] != "B" and peaks[-1] == "B"                    # blue overtakes red and green on the way
    crossing = next(i for i, ch in enumerate(peaks) if ch == "B") // 3 + 1     # three reference reads a block
    soaks = _soaks(blocks)
    assert soaks and soaks[0] < crossing                           # the first soak: blue rising under the peak
    assert any(s > crossing for s in soaks)                        # and heat still goes in after the crossing
    assert result.converged and result.final_k < 1.05
    by_block = {b["block"]: b for b in blocks}
    scales = [by_block[s + 1]["k"] for s in soaks]
    assert scales == sorted(scales, reverse=True) and scales[-1] < 1.4


def test_without_a_known_cold_channel_a_falling_mover_names_no_direction():
    """Nothing says which way is warm, and "the mover falls" is also what a cooling panel shows. The
    rising mover stays the reading of an unanchored run: no soak, the flagged budget exit as before."""
    result, blocks, peaks, _panel = _cold_panel_run(0.70)
    assert set(peaks) == {"B"} and _soaks(blocks) == []
    assert not result.converged and result.blocks == 12 and result.needs_adjudication


def test_a_cooling_panel_is_not_soaked_when_its_cold_channel_falls_under_another_peak():
    # Red is the peak; blue, the cold channel, loses 0.0012 a block: the mover FALLS by more than the
    # drift threshold. A fall alone never soaks: the cold channel's share must be the one that gains.
    state = {"reads": 0}

    def measure(patch):
        if patch.role != "neutral_ref":
            return Reading(xyz=(50.0, 50.0, 50.0), yxy=(50.0, 0.3127, 0.329), ok=True)
        block = state["reads"] // 3
        state["reads"] += 1
        xyz = _xyz(1.0, 0.985, 0.96 - 0.0012 * block, REF_NITS)
        return Reading(xyz=xyz, yxy=(xyz[1], 0.3127, 0.329), ok=True)

    result, blocks = _controller(measure, cold_channel="B", k_start=1.6)
    assert _soaks(blocks) == [] and all(b["k"] == 1.0 for b in blocks)
    assert result.digest["drift_direction"] == "cooling"


# ---------------------------------------------------------------------------- warm carry-over
def test_the_session_memory_needs_a_settled_panel_and_a_recent_read():
    _SESSION_THERMAL.pop("t-session", None)
    assert session_known_warm("t-session", now=10.0) is False          # never seen
    session_thermal_note("t-session", now=10.0)
    assert session_known_warm("t-session", now=11.0) is False          # read, but never judged settled
    session_thermal_note("t-session", now=20.0, settled=True)
    assert session_known_warm("t-session", now=20.0 + SESSION_WARM_GAP_S) is True
    assert session_known_warm("t-session", now=21.0 + SESSION_WARM_GAP_S) is False   # parked too long
    session_thermal_note("t-session", now=400.0, settled=False)
    assert session_known_warm("t-session", now=401.0) is False
    assert session_known_warm(None) is False
    session_thermal_note(None, settled=True)                           # no session: nothing kept
    _SESSION_THERMAL.pop("t-session", None)


def _loop_run(session, *, start_temp, allow=True):
    def grey(n):
        return (PQ.nits_to_cv(n),) * 3

    patches = [grey(n) for n in (1.0, 3.0, 9.0, 30.0, 110.0, 300.0)] * 4
    panel = SyntheticPanel(transfer=PQ, load_thermal=True, start_temp=start_temp)
    loads: list[int] = []

    def measure(patch):
        if patch.label == "thermal_load":
            loads.append(max(patch.rgb))
        return panel(patch)

    result = run_measure_loop(patches=patches, transfer=PQ, measure=measure,
                              config=MeasureLoopConfig(preheat="always", thermal_session=session,
                                                       preheat_allow_soak=allow))
    content_cap = max(max(p) for p in patches)
    return result, any(cv > content_cap for cv in loads)


def test_a_stage_after_a_settled_stage_of_the_same_run_injects_no_heat():
    session = "run-carry-over"
    _SESSION_THERMAL.pop(session, None)
    _first, soaked_cold = _loop_run(session, start_temp=0.0)
    assert soaked_cold                                                 # a cold first stage is soaked
    assert session_known_warm(session)
    # The next stage of the run meets a panel that reads cold again (a load change, a pipeline change):
    # it holds the load and settles, and says why no heat went in.
    second, soaked_again = _loop_run(session, start_temp=0.0)
    assert not soaked_again
    policy = (second.digest.get("preheat") or {}).get("soak_policy")
    assert policy == {"allow_soak": False, "carried_warm": True}
    # Another run, or the same panel without the token, decides alone as before.
    _other, soaked_other = _loop_run(None, start_temp=0.0)
    assert soaked_other
    _SESSION_THERMAL.pop(session, None)


def test_a_panel_that_may_not_be_soaked_is_never_driven_above_its_content():
    result, soaked = _loop_run(None, start_temp=0.0, allow=False)
    assert not soaked
    assert (result.digest.get("preheat") or {}).get("soak_policy") == {"allow_soak": False, "carried_warm": False}


def _rewarm_in_a_warm_session(session, *, allow=True):
    """The mid-stage re-warm (what the drift checkpoint calls when the reference moved) of a stage
    whose run remembers the panel as warm, on a panel that reads cold. Returns ``(the soak's policy,
    was the panel driven above its content)``."""
    def grey(n):
        return (PQ.nits_to_cv(n),) * 3

    patches = [grey(n) for n in (1.0, 3.0, 9.0, 30.0, 110.0, 300.0)] * 4
    panel = SyntheticPanel(transfer=PQ, load_thermal=True, start_temp=0.0)
    loads: list[int] = []

    def measure(patch):
        if patch.label == "thermal_load":
            loads.append(max(patch.rgb))
        return panel(patch)

    loop = _Loop(patches=patches, transfer=PQ, measure=measure, ndjson=_NdjsonWriter(None), events=None,
                 config=MeasureLoopConfig(preheat="always", thermal_session=session, preheat_allow_soak=allow))
    session_thermal_note(session, settled=True)          # the preheat of this stage settled moments ago
    assert session_known_warm(session)
    loop._rewarm(phase="main")
    return loop.soak_policy, any(cv > max(max(p) for p in patches) for cv in loads)


def test_a_mid_stage_rewarm_may_still_inject_heat_in_a_session_known_warm():
    """Red-team 2026-12-15: the stage's own reads keep the session "known warm", so the carry-over
    switched the heat off in the one soak that answers a drift the checkpoint had just measured."""
    session = "run-rewarm"
    _SESSION_THERMAL.pop(session, None)
    policy, soaked = _rewarm_in_a_warm_session(session)
    assert policy == {"allow_soak": True, "carried_warm": False}
    assert soaked                                                      # the cold panel got its heat
    # The START of the next stage is still carried: same session, same cold-reading panel, no heat.
    session_thermal_note(session, settled=True)
    _second, soaked_at_stage_start = _loop_run(session, start_temp=0.0)
    assert not soaked_at_stage_start
    _SESSION_THERMAL.pop(session, None)


def test_a_mid_stage_rewarm_never_injects_heat_into_a_panel_that_may_not_be_soaked():
    session = "run-rewarm-emissive"
    _SESSION_THERMAL.pop(session, None)
    policy, soaked = _rewarm_in_a_warm_session(session, allow=False)   # an emissive panel's config
    assert policy == {"allow_soak": False, "carried_warm": False} and not soaked
    _SESSION_THERMAL.pop(session, None)
