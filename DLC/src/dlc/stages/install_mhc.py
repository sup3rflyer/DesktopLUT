"""Stage 4b — install-mhc: push derived MHC params and bake the profile.

Routes through ``controller.py`` (the v1 contract): set primaries, set white,
set base grayscale, then ``mhc.apply`` (which runs DesktopLUT's proven
``GenerateAndInstallMhcProfile``) and ``maintenance.verify_mhc``. Surfaces the
install/verify outcome; the assistant judges whether to proceed to measurement.
"""

from __future__ import annotations

import sys
import time
from typing import Any, Callable, Optional

from ..runs import RunContext
from ..stage import StageResult
from . import _common

# The DWM hook acknowledges a freshly published standing stage (C++ src/mhc_fallback.h) only once dwm.exe has
# presented a frame with it, so a maintenance.verify_mhc straight after mhc.apply can read `fallback.shown: false`
# for a profile that is on screen a frame or two later. While the report is "software, not shown yet", re-ask a few
# times (about half a second in all) before calling it a verify failure. Module-level so tests stay instant.
SHOWN_POLL_INTERVAL_S = 0.1
SHOWN_POLL_ATTEMPTS = 5
_sleep: Callable[[float], None] = time.sleep


def _awaiting_hook(verified: Any) -> bool:
    """Windows did not verify, and the software fallback says the hook has the stage but has not drawn it yet."""
    if not isinstance(verified, dict) or verified.get("verified"):
        return False
    fallback = verified.get("fallback")
    return isinstance(fallback, dict) and fallback.get("state") == "software" and fallback.get("shown") is not True


def settle_verify(controller, monitor: int, mode: str, verified: Any, *,
                  sleep: Optional[Callable[[float], None]] = None,
                  attempts: Optional[int] = None, interval_s: Optional[float] = None) -> Any:
    """``verified`` (a ``maintenance.verify_mhc`` result), re-read while the hook has yet to draw the profile
    (bounded: ``attempts`` × ``interval_s``). Any other result comes back unchanged without a pipe call."""
    sleep = sleep if sleep is not None else _sleep
    attempts = SHOWN_POLL_ATTEMPTS if attempts is None else attempts
    interval_s = SHOWN_POLL_INTERVAL_S if interval_s is None else interval_s
    for _ in range(max(0, attempts)):
        if not _awaiting_hook(verified):
            break
        sleep(interval_s)
        verified = controller.verify_mhc(monitor, mode)
    return verified


def applied_by(verified: Any) -> tuple[bool, Optional[dict], bool, Optional[str]]:
    """``(verify_ok, fallback, via_hook, applied_by)`` from a ``maintenance.verify_mhc`` result. Windows never
    verifies a profile on a display whose colour store is another monitor's (a standby TV listed first): DesktopLUT's
    DWM hook then draws it (C++ src/mhc_fallback.h). Drawn = the meter sees the profile."""
    verify_ok = bool(verified.get("verified")) if isinstance(verified, dict) else False
    fallback = verified.get("fallback") if isinstance(verified, dict) else None
    fallback = fallback if isinstance(fallback, dict) else None
    via_hook = (not verify_ok and fallback is not None and fallback.get("state") == "software"
                and fallback.get("shown") is True)
    return verify_ok, fallback, via_hook, ("windows" if verify_ok else ("dwm_hook" if via_hook else None))


def build(args, ctx: RunContext) -> StageResult:
    mode = _common.run_mode(args, ctx)
    result = StageResult("install-mhc")

    state = _common.load_dlc_state(ctx)
    params = state.get("mhc_params")
    if not params:
        result.fail("no_params", "no MHC params in the run-record; run build-mhc first")
        return result

    monitor = params.get("monitor", args.monitor)
    controller = _common.make_controller(args, ctx)

    # Precondition: we should be in calibration mode (layers cleared).
    try:
        cal = controller.calibration_status()
    except Exception as exc:  # noqa: BLE001
        result.fail("pipe_error", f"calibration.status failed: {type(exc).__name__}: {exc}")
        return result
    calibration_active = bool(cal.get("active"))
    if not calibration_active:
        result.anomaly("not_in_calibration", "DesktopLUT is not in calibration mode; run enter-neutral first", "medium")

    primaries = params["primaries"]
    # mhc.set_white sets the MATRIX's DISPLAY-primaries white (C++ customPrimaries.Wx/Wy →
    # displayToXYZ). For the matrix to perform the native→D65 white move, displayToXYZ must be
    # built with the panel's MEASURED NATIVE white — NOT the D65 target (the target is hardcoded
    # in the C++ srcPrimaries). This aligns the standalone stage with the orchestrator
    # (calibrate.py build-install-mhc), which already sends native white for HDR. NOTE: native
    # white is NECESSARY but was NOT sufficient — the C++ matrix multiply order was also reversed
    # (computed src·inv(disp) instead of inv(disp)·src), which is the fix that actually corrects
    # HDR white (mhc_icc.cpp ComputeMHC2Matrix; see the mhc2-matrix-order memo). set_white's name
    # is misleading: it sets the display white, not the target.
    display_white = params.get("measured_white") or params["white"]
    target_white = params["white"]
    base = params["base_grayscale"]
    base_lut = params.get("base_lut")
    gamma = float(params.get("target_gamma", 2.2))

    try:
        controller.set_primaries(monitor, mode, primaries)
        result.action("pushed measured primaries")
        controller.set_white(monitor, mode, display_white["x"], display_white["y"])
        result.action(f"pushed native display white x={display_white['x']} y={display_white['y']} (matrix targets D65)")
        # Custom (non-D65) target white is not yet honoured — the C++ matrix target is hardcoded
        # D65, so flag a custom request rather than silently ignoring it (needs wbGains/src-white).
        if abs(target_white["x"] - 0.3127) > 1.5e-3 or abs(target_white["y"] - 0.3290) > 1.5e-3:
            result.anomaly(
                "custom_target_white_unsupported",
                f"target white ({target_white['x']},{target_white['y']}) != D65; the MHC matrix "
                "targets D65 (hardcoded src), so the custom target is not applied",
                "medium",
            )
        # Base EOTF/tone rides a DLC-owned per-channel 1D .cube (set_base_lut → sourceIs1DCube), which
        # locks DesktopLUT's grayscale editor + Reset button so the refine never squats in the
        # user-editable correctionGrayscale slot ([[dlc-must-not-own-mhc-user-layers]]). Falls back to the
        # 32-point set_base_grayscale only when no cube was built (e.g. <2 neutral patches).
        if base_lut and base_lut.get("cube_path"):
            controller.set_base_lut(monitor, mode, base_lut["cube_path"], base_lut.get("peak_nits", 0.0))
            result.action("pushed base 1D-LUT cube (set_base_lut)")
            ncg = 32                                    # clear any legacy non-identity correctionGrayscale
            controller.set_correction_grayscale(
                monitor, mode, ncg, [j / (ncg - 1) for j in range(ncg)],
                {ch: [1.0] * ncg for ch in ("r", "g", "b")}, gamma=gamma)
        else:
            controller.set_base_grayscale(
                monitor, mode, base["point_count"], base["points"], base["deviations"], gamma=gamma)
            result.action(f"pushed base grayscale ({base['point_count']} points)")
        applied = controller.apply_mhc(monitor, mode)
        result.action("applied MHC (GenerateAndInstallMhcProfile)")
        verified = settle_verify(controller, monitor, mode, controller.verify_mhc(monitor, mode))
        result.action("verified MHC association")
    except Exception as exc:  # noqa: BLE001
        result.fail("apply_error", f"MHC push/apply failed: {type(exc).__name__}: {exc}")
        return result

    result.raw["apply"] = applied
    result.raw["verify"] = verified
    # Both the C++ DoMhcApply and the mock return {"monitor_mode", "mhc": {"applied": true,
    # "profile_name": ...}} — read applied/profile_name from the mhc object (top-level
    # profile_name kept as a tolerant fallback). fable Phase 9: the previous logic ended with
    # `applied.get("ok") is not False`, which is True for ANY result dict (the ok/error
    # envelope never reaches here — controller.call raises on error), so install_ok could
    # never be False; a response that doesn't confirm application must NOT read as installed.
    mhc_obj = applied.get("mhc") if isinstance(applied, dict) else None
    mhc_obj = mhc_obj if isinstance(mhc_obj, dict) else {}
    profile_name = mhc_obj.get("profile_name") or (applied.get("profile_name") if isinstance(applied, dict) else None)
    mhc_applied = bool(mhc_obj.get("applied"))
    install_ok = mhc_applied or bool(profile_name)
    if not install_ok:
        result.anomaly("apply_unconfirmed",
                       "mhc.apply returned ok but did not confirm an applied profile", "high")
    verify_ok, fallback, via_hook, applied_by_who = applied_by(verified)
    if via_hook:
        result.anomaly("applied_by_hook",
                       "Windows cannot reach this display's hardware (its colour store is another monitor's); "
                       "DesktopLUT's DWM hook draws the profile instead, so measurements see it", "medium")
    elif not verify_ok:
        detail = ""
        if fallback is not None:
            why = fallback.get("why")
            detail = f" (software fallback: {fallback.get('state')}{', ' + why if why else ''})"
        result.anomaly("verify_failed", "maintenance.verify_mhc did not confirm an applied profile" + detail, "high")

    result.preconditions = {"params_present": True, "calibration_active": calibration_active}
    result.metrics = {
        "monitor": monitor,
        "mode": mode,
        "profile_name": profile_name,
        "applied": install_ok,
        "verified": verify_ok,
        "applied_by": applied_by_who,
        "fallback": fallback,
        "base_grayscale_points": base["point_count"],
    }
    result.advice = {
        "default_policy_verdict": "measure_post_mhc" if (install_ok and (verify_ok or via_hook)) else "investigate",
        "reasons": [
            "MHC installed and verified; measure to drive the refine loop"
            if (install_ok and verify_ok)
            else "MHC installed and drawn by the DWM hook (Windows cannot reach this display); measure to drive "
                 "the refine loop" if (install_ok and via_hook)
            else "install/verify incomplete (see anomalies)"
        ],
    }
    return result


def main(argv: list[str] | None = None) -> int:
    parser = _common.base_parser("DLC install-mhc: push params + apply/verify")
    args = parser.parse_args(argv)
    ctx = _common.resolve_run(args, create=False)
    args.run = ctx.root
    result = build(args, ctx)
    _common.emit_and_record(ctx, result)
    return 0


if __name__ == "__main__":
    sys.exit(main())
