"""Neutrality gate, build-correction restore and the strict calibration.exit (2026-12-15).

The 2026-12-14 SDR characterize run (``runs/20261214_144054_008297_sdr_asus_proart_pa32ucxr``):
DesktopLUT refused ``calibration.enter`` (a standby LG TV made the display's colour store
unreachable while the hardware still held the calibration), ``clear-native`` swallowed the refusal
as "calibration pipe unreachable", ``hardware-readiness`` skipped its neutral checks (they ran only
after ``enter-neutral``), and the DIP was learned from the calibrated sRGB stack (red 0.637/0.327
instead of the native 0.696/0.304). These tests replay that run's recorded state offline and pin
each of the four fixes.
"""

from __future__ import annotations

import copy
import json
from pathlib import Path
from typing import Any

import pytest

from dlc import neutral_audit as na
from dlc.calibrate import Decision
from dlc.controller import CalibrationController
from dlc.desktoplut_client import DesktopLutApiError
from test_calibrate import _CHAR, _make  # the orchestrator test helpers (same tests dir)

# Gitignored real-run fixture (owner's machine); the tests that need it skip elsewhere.
_RUN = (Path(__file__).resolve().parents[1] / "runs"
        / "20261214_144054_008297_sdr_asus_proart_pa32ucxr" / "dlc_state.json")
_MAIN_RUN = Path("H:/Projects/DesktopLUT/DLC/runs/20261214_144054_008297_sdr_asus_proart_pa32ucxr/dlc_state.json")

_REFUSAL = ("Windows cannot change this display's calibration while LG TV SSCR2 is connected in standby: "
            "turn LG TV SSCR2 on and back to standby once, or unplug it")


def _fixture() -> dict[str, Any]:
    for path in (_RUN, _MAIN_RUN):
        if path.exists():
            return json.loads(path.read_text(encoding="utf-8"))["calib"]
    pytest.skip("the 2026-12-14 run folder is not on this machine (gitignored fixture)")


def _write_cube(path: Path) -> Path:
    path.write_text('TITLE "user"\nLUT_3D_SIZE 2\n' + "0 0 0\n" * 8, encoding="utf-8")
    return path


def _refusing(ctrl: CalibrationController, message: str = _REFUSAL) -> CalibrationController:
    def refuse(*_a: Any, **_k: Any) -> Any:
        raise DesktopLutApiError(message)
    ctrl.enter_neutral = refuse  # type: ignore[method-assign]
    return ctrl


# ---------------------------------------------------------------------------
# neutral_violations on the recorded audit
# ---------------------------------------------------------------------------
def test_replay_recorded_audit_is_refused():
    """The audit hardware-readiness recorded on 2026-12-14 (calibration mode not active, the
    user's 3D LUT still loaded, the calibrated MHC applied) is refused mechanically."""
    calib = _fixture()
    audit = calib["stages"]["hardware-readiness"]["digest"]["neutral_audit"]
    assert audit["calibration_status"]["active"] is False             # what was on the screen
    assert audit["runtime"]["cube_path"].endswith("_sRGB_g22_120n.cube")
    assert audit["after_enter_neutral"] is False                     # ...and why it was not checked
    v = na.neutral_violations(audit, require_profile=True)
    assert any("not in calibration mode for 0:SDR" in x for x in v)
    assert any("a 3D LUT is still loaded for 0:SDR" in x and "_sRGB_g22_120n.cube" in x for x in v)
    # Had the identity association landed and been displaced, the name check refuses that too.
    displaced = copy.deepcopy(audit)
    displaced["neutral_profile"] = {"profile_name": "DesktopLUT_Mon0_SDR_identity.icm"}
    assert any("DesktopLUT_Mon0_SDR_360945031.icm, not the identity profile" in x
               for x in na.neutral_violations(displaced))
    # A run that measures the current state on purpose (fald-profile --no-native) is not refused
    # for the session; only the layer checks remain.
    assert na.neutral_violations(audit, require_profile=False, require_session=False) == []


def test_session_checks_skip_what_was_unreadable():
    """An unreadable calibration.status is a note, not a refusal; names are compared only when
    both are known."""
    audit = {"key": "0:SDR", "calibration_status": {}, "runtime": {}, "mhc_associated": True,
             "profile_name": None, "neutral_profile": {"profile_name": "identity.icm"}}
    assert na.neutral_violations(audit) == []
    audit["calibration_status"] = {"active": True}
    audit["profile_name"] = "identity.icm"
    assert na.neutral_violations(audit) == []


# ---------------------------------------------------------------------------
# the flows, replaying the recorded refusal against the mock pipe
# ---------------------------------------------------------------------------
def test_replay_characterize_refusal_aborts_and_writes_no_dip(tmp_path: Path):
    """characterize runs enter-neutral now: the recorded refusal aborts the run before any read,
    with DesktopLUT's own words, and the DIP store is not touched."""
    recorded = _fixture()["stages"]["clear-native"]["digest"]["error"]
    message = recorded.split(": ", 1)[1]
    assert message == _REFUSAL
    ctrl = _refusing(CalibrationController.mock(), message)
    calib = _make(tmp_path, "char_refused", controller=ctrl, characterize_config=_CHAR)
    result = calib.run("characterize")
    assert result.status == "aborted"
    assert result.digest["aborted_at"] == "enter-neutral"
    assert "LG TV SSCR2" in json.dumps(result.digest)
    assert "characterize" not in calib.calib["stages"]
    assert calib._dip() is None


def test_replay_build_correction_refusal_is_not_pipe_unreachable(tmp_path: Path):
    """clear-native (build-correction) no longer reports a refusal as an unreachable pipe and
    carries on: it aborts with the server's message."""
    ctrl = _refusing(CalibrationController.mock())
    calib = _make(tmp_path, "bc_refused", controller=ctrl,
                  decision_overrides={"probe-match:build": Decision("skip")})
    result = calib.run("build-correction")
    assert result.status == "aborted" and result.digest["aborted_at"] == "clear-native"
    text = json.dumps(result.digest)
    assert "LG TV SSCR2" in text and "unreachable" not in text
    assert "probe-match" not in calib.calib["stages"]


def test_clear_native_transport_failure_with_a_reachable_preflight_fails_hard(tmp_path: Path):
    """Only a pipe that preflight ALSO found down stays best-effort."""
    ctrl = CalibrationController.mock()

    def broken(*_a: Any, **_k: Any) -> Any:
        raise TimeoutError("pipe read timed out")
    ctrl.enter_neutral = broken  # type: ignore[method-assign]
    calib = _make(tmp_path, "bc_timeout", controller=ctrl,
                  decision_overrides={"probe-match:build": Decision("skip")})
    result = calib.run("build-correction")
    assert result.status == "aborted" and result.digest["aborted_at"] == "clear-native"
    assert "preflight reached the DesktopLUT pipe" in json.dumps(result.digest)


def test_clear_native_associates_identity_even_when_no_mhc_was_enabled(tmp_path: Path):
    """Windows keeps the last MHC2 transform whatever DesktopLUT's settings say: clear-native
    associates the identity profile unconditionally, like enter-neutral."""
    ctrl = CalibrationController.mock()
    assert not (ctrl.state().get("mhc") or {}).get("0:SDR")           # nothing of ours enabled
    calib = _make(tmp_path, "bc_identity", controller=ctrl,
                  decision_overrides={"probe-match:build": Decision("skip")})
    calib.stage_preflight()
    outcome = calib.stage_clear_native()
    assert outcome.digest["cleared"] is True
    neutral = outcome.digest["neutral_profile"]
    assert neutral["P_source"] == "bootstrap" and neutral["profile_name"]
    assert ctrl.state()["mhc"]["0:SDR"]["profile_name"] == neutral["profile_name"]


def test_characterize_refuses_a_session_that_did_not_hold(tmp_path: Path):
    """enter-neutral succeeded but the display is not neutral at the first read (here: a 3D LUT
    reappeared, as after a DesktopLUT restart that reloaded the user's cube): hardware-readiness
    refuses instead of learning the DIP through it."""
    ctrl = CalibrationController.mock()
    real_state = ctrl.state

    def state_with_cube() -> dict[str, Any]:
        out = real_state()
        if (out.get("mhc") or {}).get("0:SDR"):                     # once the identity landed
            out.setdefault("runtime", {})["0:SDR"] = {"cube_path": "C:/user/sRGB.cube"}
        return out
    ctrl.state = state_with_cube  # type: ignore[method-assign]
    calib = _make(tmp_path, "char_cube", controller=ctrl, characterize_config=_CHAR)
    result = calib.run("characterize")
    assert result.status == "aborted" and result.digest["aborted_at"] == "hardware-readiness"
    assert "a 3D LUT is still loaded for 0:SDR" in json.dumps(result.digest)
    assert calib._dip() is None


def test_characterize_after_enter_neutral_is_checked_and_completes(tmp_path: Path):
    ctrl = CalibrationController.mock()
    calib = _make(tmp_path, "char_ok", controller=ctrl, characterize_config=_CHAR)
    result = calib.run("characterize")
    assert result.status == "completed"
    assert ctrl.calibration_status()["active"] is False                # restored + exited


# ---------------------------------------------------------------------------
# build-correction restores the user's setup (post-calibration note 5)
# ---------------------------------------------------------------------------
def test_build_correction_restores_the_user_setup_on_completion(tmp_path: Path):
    ctrl = CalibrationController.mock()
    user_cube = _write_cube(tmp_path / "user.cube")
    ctrl.set_3dlut(0, "SDR", str(user_cube))
    calib = _make(tmp_path, "bc_done", controller=ctrl,
                  decision_overrides={"probe-match:build": Decision("skip")})
    result = calib.run("build-correction")
    assert result.status == "completed"
    assert result.digest["display_restored"] is True
    assert ctrl.calibration_status()["active"] is False
    assert ctrl.state()["runtime"]["0:SDR"]["cube_path"] == str(user_cube)


def test_build_correction_restores_on_abort_but_not_on_the_ccxxmake_pause(tmp_path: Path):
    from dlc.adjudication import AdjudicationRequired, MappingAdjudicator

    ctrl = CalibrationController.mock()
    user_cube = _write_cube(tmp_path / "user.cube")
    ctrl.set_3dlut(0, "SDR", str(user_cube))
    paused = _make(tmp_path, "bc_pause", controller=ctrl, adjudicator=MappingAdjudicator({}))
    with pytest.raises(AdjudicationRequired):
        paused.run("build-correction")
    assert ctrl.calibration_status()["active"] is True                 # native while ccxxmake runs

    resumed = _make(tmp_path, "bc_pause", controller=ctrl,
                    decision_overrides={"probe-match:build": Decision("abort")})
    result = resumed.run("build-correction")
    assert result.status == "aborted"
    assert ctrl.calibration_status()["active"] is False
    assert ctrl.state()["runtime"]["0:SDR"]["cube_path"] == str(user_cube)
    assert resumed.calib["snapshot_restore"]["restored"] is True
