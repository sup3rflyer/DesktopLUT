"""In-process DesktopLUT API simulator for DLC development."""

from __future__ import annotations

import math

import time
from copy import deepcopy
from dataclasses import dataclass, field
from functools import lru_cache
from pathlib import Path
from typing import Any

from .desktoplut_client import CONTRACT_VERSION, DesktopLutCommand, DesktopLutResponse, DesktopLutTransport


class _MockApiError(Exception):
    """Internal: a request the C++ server would reject (mirrored error text)."""


_GS_CHANNELS = ("r", "g", "b")


def _identity_correction_grayscale(is_hdr: bool, point_count: int = 20) -> dict[str, Any]:
    """C++ ``GrayscaleSettings::initLinear`` (SDR: slot i at signal (i/(N-1))**2) /
    ``initLinearPQ`` (HDR: i/(N-1)) with unit deviations — what the settings loader fills in, so a
    real build reports an identity curve (never empty points) for a display with no correction."""
    n = max(2, int(point_count))
    ts = [i / (n - 1) for i in range(n)]
    return {"enabled": False, "point_count": n,
            "points": [t if is_hdr else t * t for t in ts],
            "deviations": {ch: [1.0] * n for ch in _GS_CHANNELS}}


def _floats(v: Any) -> list[float]:
    return [float(x) for x in v] if isinstance(v, list) else []


_GS_POINT_COUNTS = (10, 20, 32)   # C++ IsValidGrayscalePointCount (src/grayscale_validate.h)
_GS_EPS = 1e-4                    # C++ ipc_grayscale.h: float noise below 0 is clamped
_GS_MAX_LEVEL = 2.0               # C++ kMaxGrayscalePointLevel (above 1 saturates in the bake)


class GrayscalePayloadError(ValueError):
    """A grayscale payload the C++ refuses (ipc_grayscale::GrayscaleFromPayload); message mirrored."""


def _exact_array(v: Any, n: int, lo: float, hi: float, name: str) -> list[float] | None:
    """C++ ``ReadExactArray``: absent/null -> None; else exactly ``n`` finite numbers in [lo, hi]."""
    if v is None:
        return None
    if not isinstance(v, list):
        raise GrayscalePayloadError(f"{name} must be an array")
    if len(v) != n:
        raise GrayscalePayloadError(
            f"{name} must have exactly point_count ({n}) values, got {len(v)}")
    out = []
    for e in v:
        if (isinstance(e, bool) or not isinstance(e, (int, float)) or not math.isfinite(e)
                or e < lo or e > hi):
            raise GrayscalePayloadError(f"{name} values must be finite numbers in [{lo}, {hi}]")
        out.append(float(e))
    return out


def _apply_grayscale_payload(existing: dict[str, Any] | None, p: dict[str, Any],
                             is_hdr: bool = False) -> dict[str, Any]:
    """C++ ``ApplyGrayscalePayload`` -> ``ipc_grayscale::GrayscaleFromPayload``: what DesktopLUT
    STORES for a grayscale payload, or :class:`GrayscalePayloadError` (the C++ refuses it and leaves
    the slot untouched). point_count must be 10/20/32 (absent: len(points), else the slot's current
    count); every array exactly point_count long; points in [0, 2] (absent: the mode's identity
    curve, never a uniform ramp); gains in [0, 8]; luminance scales the points (product <= 2);
    luminance without rgb recovers the balance from deviations only when deviations were sent.
    ``enabled`` is forced true. ``luminance`` / ``rgb`` / ``editor_points`` are MOCK-ONLY test
    probes the C++ does not keep — production DLC reads only the four wire keys."""
    pcv = p.get("point_count")
    pts_raw = p.get("points")
    if pcv is not None:
        if (isinstance(pcv, bool) or not isinstance(pcv, (int, float)) or not math.isfinite(pcv)
                or pcv != math.floor(pcv)):
            raise GrayscalePayloadError("point_count must be an integer")
        pc = int(pcv)
    elif isinstance(pts_raw, list):
        pc = len(pts_raw)
    else:
        pc = int((existing or {}).get("point_count") or 20)
    if pc not in _GS_POINT_COUNTS:
        raise GrayscalePayloadError("point_count must be 10, 20 or 32")
    dev = p.get("deviations")
    rgb = p.get("rgb")
    if dev is not None and not isinstance(dev, dict):
        raise GrayscalePayloadError("deviations must be an object")
    if rgb is not None and not isinstance(rgb, dict):
        raise GrayscalePayloadError("rgb must be an object")
    pts = _exact_array(pts_raw, pc, -_GS_EPS, _GS_MAX_LEVEL, "points")
    lum = _exact_array(p.get("luminance"), pc, 0.0, 8.0, "luminance")
    raw = {ch: _exact_array((dev or {}).get(ch), pc, 0.0, 8.0, f"deviations.{ch}") for ch in _GS_CHANNELS}
    bal = {ch: _exact_array((rgb or {}).get(ch), pc, 0.0, 8.0, f"rgb.{ch}") for ch in _GS_CHANNELS}
    have_dev = [raw[ch] is not None for ch in _GS_CHANNELS]
    have_bal = [bal[ch] is not None for ch in _GS_CHANNELS]
    if any(have_dev) and not all(have_dev):
        raise GrayscalePayloadError("deviations needs r, g and b")
    if any(have_bal) and not all(have_bal):
        raise GrayscalePayloadError("rgb needs r, g and b")
    have_dev, have_rgb, have_lum = all(have_dev), all(have_bal), lum is not None

    points = (list(pts) if pts is not None
              else _identity_correction_grayscale(is_hdr, pc)["points"])
    if have_lum:
        points = [a * b for a, b in zip(points, lum)]
    for k, v in enumerate(points):
        if v > _GS_MAX_LEVEL:
            raise GrayscalePayloadError(f"points x luminance must stay within [0, 2] (point {k})")
    points = [max(0.0, v) for v in points]

    if have_rgb:
        gains = {ch: list(bal[ch]) for ch in _GS_CHANNELS}
    elif have_lum and have_dev:
        gains = {ch: [(raw[ch][k] / lum[k]) if abs(lum[k]) > 1e-6 else 1.0 for k in range(pc)]
                 for ch in _GS_CHANNELS}
    elif have_dev and not have_lum:
        gains = {ch: list(raw[ch]) for ch in _GS_CHANNELS}
    else:
        gains = {ch: [1.0] * pc for ch in _GS_CHANNELS}
    for ch in _GS_CHANNELS:
        if any((not math.isfinite(v)) or v < 0.0 or v > 8.0 for v in gains[ch]):
            raise GrayscalePayloadError("recovered per-channel balance out of range (deviations / luminance)")

    out: dict[str, Any] = {"enabled": True, "point_count": pc, "points": points, "deviations": gains}
    if have_lum:
        out["luminance"] = list(lum)
        out["editor_points"] = list(points)   # what the editor's main slider shows = the stored points
    if rgb is not None:
        out["rgb"] = deepcopy(rgb)
    return out


def _fald_file_has_boost(path: Path) -> bool:
    """C++ FaldPanelFileHasBoost: an FLD4 header whose word 48 (boost step count) is 1..24."""
    import struct
    try:
        head = path.read_bytes()[: 49 * 4]
    except OSError:
        return False
    if len(head) != 49 * 4 or struct.unpack("<I", head[:4])[0] != 0x464C4434:
        return False
    return 1 <= struct.unpack("<I", head[48 * 4:49 * 4])[0] <= 24


def _fald_file_transfer(path: Path) -> str | None:
    """C++ FaldPanelFileTransfer: 'pq' for FLD1/FLD2, FLD3/FLD4 word 40 (0 pq / 1 gamma), None when unreadable."""
    import struct
    try:
        head = path.read_bytes()[: 41 * 4]
    except OSError:
        return None
    if len(head) < 4:
        return None
    magic = struct.unpack("<I", head[:4])[0]
    if magic in (0x464C4431, 0x464C4432):
        return "pq"
    if magic in (0x464C4433, 0x464C4434) and len(head) == 41 * 4:
        code = struct.unpack("<I", head[40 * 4:41 * 4])[0]
        return {0: "pq", 1: "gamma"}.get(code)
    return None


# runtime.fald_starfield (C++ DoFaldStarfield, work guide S1): pipe key -> (lo, hi, integer, refusal text). The order
# and the texts are the C++ table's, word for word; the defaults are dlc.fald.starfield.StarfieldParams'.
_FALD_STAR_KEYS: dict[str, tuple[float, float, bool, str]] = {
    "even": (0.0, 1.0, False, "even must be 0..1"),
    "target_gain": (0.05, 2.0, False, "target_gain must be 0.05..2"),
    "even_reach": (0.0, 12.0, True, "even_reach must be an integer 0..12"),
    "cap_nits": (0.0, 10000.0, False, "cap_nits must be 0..10000 (0 = none)"),
    "strength": (0.0, 1.0, False, "strength must be 0..1"),
    "area_lo": (0.0, 1.0e6, False, "area_lo must be 0..1000000 px^2"),
    "area_hi": (0.0, 1.0e6, False, "area_hi must be 0..1000000 px^2"),
    "peak_hi": (0.0, 10000.0, False, "peak_hi must be 0..10000 (0 = no limit)"),
    "reach": (0.0, 4.0, True, "reach must be an integer 0..4"),
    "nb_lo": (0.0, 1.0, False, "nb_lo must be 0..1"),
    "nb_hi": (0.0, 1.0, False, "nb_hi must be 0..1"),
    "target_sigma": (0.0, 4.0, False, "target_sigma must be 0..4"),
    "keep_nits": (0.0, 10000.0, False, "keep_nits must be 0..10000 (0 = no floor)"),
}
_FALD_STAR_DEFAULTS: dict[str, Any] = {"enabled": False, "auto": True,
                                       "even": 0.8, "target_gain": 1.0, "target_sigma": 0.0, "keep_nits": 100.0, "even_reach": 8,
                                       "cap_nits": 0.0, "strength": 1.0, "area_lo": 40.0, "area_hi": 160.0, "peak_hi": 0.0,
                                       "reach": 2, "nb_lo": 0.15, "nb_hi": 0.30}
# STAR TUNING (the interface's AUTO / CUSTOM; pipe key `auto`): AUTO takes these five from the panel file
# (shared/fald_starfield.h FaldStarfieldResolve = dlc.fald.starfield.resolve_auto); the stored numbers stay as they are.
_FALD_STAR_GOVERNED = ("keep_nits", "even_reach", "area_lo", "area_hi", "reach")


def _fald_star(entry: dict[str, Any] | None) -> dict[str, Any]:
    """The pair's STORED starfield settings (defaults where never set), ints for the two reaches."""
    st = {**_FALD_STAR_DEFAULTS, **((entry or {}).get("star") or {})}
    return {k: (bool(v) if k in ("enabled", "auto") else int(v) if k in ("even_reach", "reach") else float(v)) for k, v in st.items()}


@lru_cache(maxsize=16)
def _fald_star_resolved_at(path: str, size: int, mtime_ns: int) -> dict[str, Any] | None:
    """AUTO's numbers for the panel file as stamped, None when it is no usable one."""
    try:        # the engine extra's numpy: without it (the dependency-free spine) no panel file can be read
        from dlc.fald.panelfile import read_panel_file
        from dlc.fald.starfield import resolve_auto_for_panel
    except ImportError:
        return None
    try:
        res = resolve_auto_for_panel(read_panel_file(path, strict_runtime=True))
    except (OSError, ValueError):
        return None
    return {"keep_nits": res.keep_nits, "even_reach": res.even_reach, "area_lo": res.area_lo, "area_hi": res.area_hi,
            "reach": res.reach, "span": res.span}


def _fald_star_resolved(path: str) -> dict[str, Any] | None:
    """C++ ``act::FaldStarFactsForFile`` + ``FaldStarfieldResolve``: read once per file stamp; None = no usable panel file."""
    if not path:
        return None
    try:
        st = Path(path).stat()
    except OSError:
        return None
    return _fald_star_resolved_at(str(path), st.st_size, st.st_mtime_ns)


def _fald_star_effective(entry: dict[str, Any] | None) -> dict[str, Any]:
    """C++ ``act::FaldStarEffectiveOf`` (state.get ``fald_star_effective``): the governed numbers in effect + the length scale
    ``span`` (px) that follows from area_hi."""
    star = _fald_star(entry)
    if star["auto"]:
        res = _fald_star_resolved(str((entry or {}).get("params_path") or ""))
        if res is not None:
            return {"source": "auto", **res}
        return {"source": "fallback", "keep_nits": 100.0, "even_reach": 8, "area_lo": 40.0, "area_hi": 160.0, "reach": 2, "span": 12}
    from dlc.fald.starfield import star_span
    # (the stored numbers passed the pipe's ranges: C++'s clamp changes none of them)
    return {"source": "custom", **{k: star[k] for k in _FALD_STAR_GOVERNED}, "span": star_span(star["area_hi"])}


def _fald_file_problem(path: Path, is_hdr: bool, what: str) -> str | None:
    """C++ CheckFaldPanelFileForPipe's header half (runtime.set_fald_params, layers.set {fald: true}): None when the
    file is a FALD panel file whose transfer belongs to the mode, else the C++ error text word for word."""
    transfer = _fald_file_transfer(path)
    if transfer is None:
        return f"{what} is not a valid FALD panel file"
    if transfer != ("pq" if is_hdr else "gamma"):
        label = "gamma (SDR fit)" if transfer == "gamma" else "pq (HDR fit)"
        return f"panel file transfer {label} does not match mode {'HDR' if is_hdr else 'SDR'}"
    return None


def _fald_refusal(entry: dict[str, Any] | None, enabled: bool, is_hdr: bool) -> str:
    """C++ state.get layers[key].fald_refusal: 'none' unless the layer is on and its file is missing ('no_file') or not
    the mode's panel file ('bad_file'). The render-path refusals (lattice_mismatch, twin_routing_unconfirmed,
    build_failed, legacy_sdr) are not modelled."""
    if not enabled:
        return "none"
    path = str((entry or {}).get("params_path") or "")
    if not path or not Path(path).is_file():
        return "no_file"
    return "bad_file" if _fald_file_problem(Path(path), is_hdr, "params_path") else "none"


def _fald_state_keys(entry: dict[str, Any] | None, enabled: bool = False, is_hdr: bool = False) -> dict[str, Any]:
    """The fald_* keys C++ HandleStateGet puts into layers[key] for every pair."""
    entry = entry or {}
    path = str(entry.get("params_path") or "")
    out: dict[str, Any] = {"fald_params_path": path, "fald_debug_mode": int(entry.get("debug_mode", 0)),
                           "fald_ped_mode": int(entry.get("ped_mode", 0)), "fald_ped_colour_in_file": False,
                           "fald_boost_in_file": _fald_file_has_boost(Path(path)) if path else False,   # FLD4 boost LUT (C12)
                           # LED lag (persisted like ped_mode): 0 off / 3 panel clock (modes 1 / 2 removed 2026-11-12)
                           "fald_temporal_mode": int(entry.get("temporal_mode", 0)),
                           # temporal mode 3 "panel clock" (2026-09-20, work guide C13): closure per tick + tick parity
                           "fald_temporal_closure": float(entry.get("closure", 0.72)),
                           "fald_temporal_parity": int(entry.get("parity", -1))}
    # starfield balancing (2026-09-19, work guide S1; runtime.fald_starfield): the switch + every numeric field
    star = _fald_star(entry)
    out["fald_starfield"] = star["enabled"]
    out.update({f"fald_star_{k}": v for k, v in star.items() if k != "enabled"})   # fald_star_auto + the STORED numbers ...
    out["fald_star_effective"] = _fald_star_effective(entry)                          # ... and the governed ones in effect
    # the always-on core's rule (shared/fald_core_mode.h): KC5 = 4, the only rule that ships (the A/B test modes, their
    # runtime.fald_core_mode and the flank fade's state fields went 2026-11-12)
    out["fald_core_mode"] = 4
    out["fald_core_mode_name"] = "KC5"
    out["fald_core_governor"] = {"active": False, "state": "idle"}
    # why the layer refuses to run (additive, 2026-12-15) + the render path's twin-context borrow drops (0..7)
    out["fald_refusal"] = _fald_refusal(entry, enabled, is_hdr)
    out["fald_twin_drops"] = 0
    transfer = _fald_file_transfer(Path(path)) if path else None
    if transfer is not None:
        out["fald_file_transfer"] = transfer
    return out


@dataclass
class MockDesktopLutState:
    running: bool = True
    corrections_enabled: bool = True
    calibration_mode: dict[str, Any] | None = None
    # The C++ calibration snapshot store (src/calib_snapshot.h), keyed by str(monitor) — the
    # mock's monitors never re-enumerate, so the index IS the display identity here. Each entry
    # is that monitor's pre-session pairs (mhc/runtime/layers/fald for both modes) plus the set of
    # modes the session entered; only calibration.exit drops them.
    snapshots: dict[str, dict[str, Any]] = field(default_factory=dict)
    mhc: dict[str, Any] = field(default_factory=dict)
    runtime: dict[str, Any] = field(default_factory=dict)
    # Live HDR-active state per monitor index (the OS advanced-color flip
    # windows.set_hdr drives). Absent ⇒ SDR. Capability is fixed (see HDR_CAPABLE).
    hdr: dict[int, bool] = field(default_factory=dict)
    # Windows ACM ("Automatically manage color for apps") per monitor index (C++ 2026-09-14, work guide
    # C8: query_monitors reads it through DisplayConfig — the DXGI colour space cannot see it). Absent
    # = off. There is no pipe verb for it (a Windows Settings toggle); tests set it on the state directly.
    acm: dict[int, bool] = field(default_factory=dict)
    # Viewing layers per "monitor:MODE" (C++ HandleStateGet "layers"): the MHC's white
    # balance / correction grayscale / Desktop Gamma bits, the HDR tonemap shader flag and the
    # per-mode FALD flag (HDR, or SDR under ACM). Absent key = all OFF (a fresh install).
    layers: dict[str, dict[str, bool]] = field(default_factory=dict)
    # FALD layer settings per "monitor:MODE" that are NOT flags (C++ FaldSettings: paramsPath, debugMode, pedMode).
    # Reported inside layers[key] like the C++ HandleStateGet; kept through calibration.enter / disable_all
    # (the C++ clears only the enabled flag).
    fald: dict[str, dict[str, Any]] = field(default_factory=dict)
    # DWM-hook LUT routing (C++ HandleStateGet "hook"): the sticky per-DWM-session
    # context->monitor assignment. ``hook_twins`` = the first two monitors are same-size/
    # same-bpc so the DLL had to ORDER-match them (the 2026-09-03 coin toss); ``hook_routing_
    # crossed`` = that order-match landed the calibrated monitor's cube on the twin (invisible
    # in the routing report — only the meter can tell, which is why dlc.hook_routing exists);
    # ``hook_pinned`` = a client swap/assign rewrote the file (entries report "pinned");
    # ``hook_confirmed`` = a client confirmed the assignment through the meter.
    hook_twins: bool = False
    # The SDR software fallback per "monitor:SDR" (C++ src/mhc_fallback.h, maintenance.verify_mhc "fallback"):
    # {state: hardware|software|not_applied|stale, why, shown, hardware_profile}. Set = the display's colour store is
    # another monitor's (a standby TV listed first), so Windows never verifies the profile. There is no pipe verb for
    # it (a Windows topology state); tests set it on the state directly.
    mhc_fallback: dict[str, dict[str, Any]] = field(default_factory=dict)
    hook_routing_crossed: bool = False
    hook_pinned: bool = False
    hook_confirmed: bool = False
    hook_routing_present: bool = True
    hook_session: str = "4242-133700000000000000"
    # FP16 overlay auto-sleep (C++ render.cpp RenderAll: the overlay hides when no monitor needs processing and
    # state.get reports overlay.awake). Awake while a shader layer that can run is on (``overlay_needed``) or a
    # runtime cube is loaded. Test knobs: ``overlay_keep_awake`` = something else needs the overlay (another
    # monitor's cube, analysis, an open editor) so it never sleeps; ``overlay_sleep_lag_polls`` = after its last user
    # went away the overlay still reports awake for this many state.get polls (the render thread's next pass).
    overlay_keep_awake: bool = False
    overlay_sleep_lag_polls: int = 0
    overlay_awake: bool = False
    overlay_lag_left: int = 0
    command_count: int = 0

    def overlay_needed(self) -> bool:
        """C++ RenderAll's anyMonitorNeedsOverlay, reduced to what the sim models: a runtime cube (not passthrough), or a
        shader layer of the monitor's LIVE mode that can run — tonemap in HDR, FALD with a panel file set (the transfer
        check happens at runtime.set_fald_params). A FALD flag without a file, or on the other mode's row, keeps the
        overlay asleep (the C++ never wakes it for a layer that cannot run). ACM is not modelled (SDR FALD = on)."""
        if self.overlay_keep_awake or any((r or {}).get("cube_path") for r in self.runtime.values()):
            return True
        for key, d in self.layers.items():
            mon, _, mode = key.partition(":")
            try:
                live = "HDR" if self.hdr.get(int(mon), False) else "SDR"
            except ValueError:
                continue
            if mode != live:
                continue
            if d.get("tonemap") and mode == "HDR":
                return True
            if d.get("fald") and (self.fald.get(key) or {}).get("params_path"):
                return True
        return False

    def overlay_tick(self, poll: bool) -> bool:
        """Advance the auto-sleep model: a needed overlay is awake now (and re-arms the lag); an unneeded one sleeps
        after ``overlay_sleep_lag_polls`` more polls. ``poll`` = a state.get observation (counts down the lag)."""
        if self.overlay_needed():
            self.overlay_awake = True
            self.overlay_lag_left = int(self.overlay_sleep_lag_polls)
        elif self.overlay_awake and poll:
            if self.overlay_lag_left > 0:
                self.overlay_lag_left -= 1
            else:
                self.overlay_awake = False
        return self.overlay_awake

    def as_dict(self) -> dict[str, Any]:
        return {
            "running": self.running,
            "suspended": False,
            "corrections_enabled": self.corrections_enabled,
            "calibration_mode": deepcopy(self.calibration_mode),
            "snapshots": deepcopy(self.snapshots),
            "mhc": deepcopy(self.mhc),
            "runtime": deepcopy(self.runtime),
            "hdr": deepcopy(self.hdr),
            # C++ reports every monitor:mode pair (absent = a fresh install, all OFF), fald settings included
            "layers": {
                k: {
                    "tonemap": False, "fald": False, "desktop_gamma": False, "white_balance": False,
                    "grayscale": False, "bypass_3dlut": False, "bypass_primaries": False,
                    "bypass_grayscale": False,
                    **({"tonemap_dynamic": False, "tonemap_target_peak": 0.0,
                        "desktop_gamma_sdr_white_nits": 80.0,
                        "desktop_gamma_baked_sdr_white_nits": (
                            80.0 if (self.layers.get(k) or {}).get("desktop_gamma")
                            and (self.mhc.get(k) or {}).get("applied") else None),
                        "refresh_trim": False}
                       if k.endswith(":HDR") else {}),
                    **(self.layers.get(k) or {}),
                    **_fald_state_keys(self.fald.get(k), bool((self.layers.get(k) or {}).get("fald")),
                                       k.endswith(":HDR")),
                }
                for k in sorted(set(self.layers) | {f"{m}:{md}" for m in (0, 1) for md in ("SDR", "HDR")})
            },
            "fald": deepcopy(self.fald),
            # C++ state.get "refresh_trim" (2026-10-23): the simulator has no DIP and no refresh rate.
            "refresh_trim": {},
            "overlay_model": {"keep_awake": self.overlay_keep_awake, "sleep_lag_polls": self.overlay_sleep_lag_polls,
                              "awake": self.overlay_awake, "lag_left": self.overlay_lag_left},
            "command_count": self.command_count,
        }


class MockDesktopLutServer:
    """Small command handler matching the DesktopLUT API contract."""

    # Fixed HDR capability per simulated monitor (mirrors query_monitors below):
    # monitor 0 is the HDR-capable primary, monitor 1 is SDR-only.
    HDR_CAPABLE = {0: True, 1: False}

    def __init__(self) -> None:
        self.state = MockDesktopLutState()
        self.refresh_trim_model = None   # Optional[Callable[[dict], dict]]: state.get "refresh_trim" (see handle)

    def handle(self, command: DesktopLutCommand) -> DesktopLutResponse:
        self.state.command_count += 1
        params = command.params or {}
        method = command.method
        try:
            if method == "state.get":
                # Wire response = the full simulated state PLUS the contract version the
                # spec defines (optional on the wire; absent = a pre-versioning C++ build).
                out = self.state.as_dict()
                out["contract_version"] = CONTRACT_VERSION
                out["hook"] = self.hook_view()
                # C++ 2026-09-13: which path renders the frame (overlay awake unless nothing needs
                # it — MockDesktopLutState.overlay_tick; the sim is never in DWM-hook mode)
                out["overlay"] = {"awake": self.state.overlay_tick(poll=True), "dwm_hook_mode": False}
                out.pop("overlay_model", None)
                # The C++ emits correction_grayscale on every mhc entry (fable Phase 9 T3), identity
                # when the display has none (the loader's initLinear) — never absent, never empty.
                for mhc_key, entry in (out.get("mhc") or {}).items():
                    entry["correction_grayscale"] = self.correction_grayscale_view(mhc_key)
                # refresh_trim: the simulator has no DIP and no refresh rate; a test / the verify simulation may
                # install a model of it (dlc.refresh_verify.sim_trim_model) that follows its DisplayConfig model
                model = getattr(self, "refresh_trim_model", None)
                if model is not None:
                    out["refresh_trim"] = model(out)
                return self.ok(out)
            if method == "hook.set_routing":
                return self.handle_hook_set_routing(params)
            if method == "corrections.disable_all":
                self._cleanup_active_gs_live()   # C++ CleanupActiveGsLive runs here too
                self.state.corrections_enabled = False
                # C++ DoDisableAll clears the shader flags of every monitor:mode (tonemap, fald in BOTH modes)
                for cur in self.state.layers.values():
                    cur["tonemap"] = False
                    cur["fald"] = False
                return self.ok({"corrections_enabled": False})
            if method == "layers.set":
                return self.handle_layers_set(params)
            if method.startswith("calibration."):
                return self.handle_calibration(method, params)
            if method.startswith("mhc."):
                return self.handle_mhc(method, params)
            if method.startswith("runtime."):
                return self.handle_runtime(method, params)
            if method == "maintenance.verify_mhc":
                # C++ DoVerifyMhc: verified = a BAKED profile (enabled && !profileName.empty())
                # that Windows reports as the display's default, on a display that does not
                # yield a shared colour-profile store. The mock has no Windows: a baked profile
                # is what Windows applies. Staged-but-never-applied params must NOT verify
                # (fable Phase 9 fidelity: the previous dict-non-empty check let a sim run
                # pass a verify gate hardware would fail).
                key = self.key(params)
                entry = self.state.mhc.get(key) or {}
                applied = bool(entry.get("applied"))
                name = entry.get("profile_name") if applied else None
                # A foreign store (the C++ never verifies there) carries the software-fallback report.
                fallback = self.state.mhc_fallback.get(key) if key.endswith(":SDR") else None
                return self.ok({
                    "verified": applied and fallback is None,
                    "expected_profile": name,
                    "windows_default": None if fallback is not None else name,
                    "store": {"key": None, "device": "", "own": fallback is None, "shared": False, "yields": False,
                              "yields_sdr": False, "yields_hdr": False, "mode": "UNKNOWN", "shared_with": []},
                    "fallback": deepcopy(fallback) if fallback is not None else None,
                })
            if method == "windows.query_profiles":
                mon = params.get("monitor")
                mon_idx = 0 if mon is None else int(mon)
                if mon_idx not in self.HDR_CAPABLE:
                    return self.ok(
                        {
                            "available": False,
                            "simulated": True,
                            "monitor": mon,
                            "profiles": [],
                            "active_profile": None,
                            "note": "could not resolve display for monitor",
                        }
                    )
                sdr_prof = (self.state.mhc.get(f"{mon_idx}:SDR") or {}).get("profile_name")
                hdr_prof = (self.state.mhc.get(f"{mon_idx}:HDR") or {}).get("profile_name")
                hdr_active = bool(self.state.hdr.get(mon_idx, False))
                active = hdr_prof if hdr_active else sdr_prof
                profs: list[dict[str, str]] = []
                if sdr_prof:
                    profs.append({"mode": "SDR", "profile": sdr_prof})
                if hdr_prof:
                    profs.append({"mode": "HDR", "profile": hdr_prof})
                return self.ok(
                    {
                        "available": True,
                        "simulated": True,
                        "monitor": mon,
                        "profiles": profs,
                        "active_profile": active,
                        "sdr_profile": sdr_prof,
                        "hdr_profile": hdr_prof,
                        "hdr_active": hdr_active,
                    }
                )
            if method == "windows.query_gamma_ramp":
                # Shaped like the C++ hardware readback of a healthy neutral panel:
                # available with an IDENTITY ramp (fable Phase 9 — was available:false,
                # which made enter-neutral's ramp-evidence branch untestable under sim).
                mon = params.get("monitor", 0)
                known = mon is None or int(mon) in self.HDR_CAPABLE
                return self.ok(
                    {
                        "available": bool(known),
                        "simulated": True,
                        "monitor": mon,
                        "gamma_ramp_loaded": False if known else None,
                        "vcgt_present": False if known else None,
                    }
                )
            if method == "windows.query_monitors":
                return self.ok(self.query_monitors())
            if method == "windows.set_hdr":
                return self.handle_set_hdr(params)
            return DesktopLutResponse(ok=False, error=f"unknown method: {method}")
        except KeyError as exc:
            return DesktopLutResponse(ok=False, error=f"missing parameter: {exc.args[0]}")
        except _MockApiError as exc:
            return DesktopLutResponse(ok=False, error=str(exc))

    def ok(self, result: dict[str, Any]) -> DesktopLutResponse:
        return DesktopLutResponse(ok=True, result=result)

    def query_monitors(self) -> dict[str, Any]:
        """A deterministic two-display layout mirroring the C++ contract shape:
        monitor 0 primary (HDR-capable), monitor 1 secondary (SDR-only). The
        hdr_active/color_space fields track windows.set_hdr so orchestrator/mapping
        tests exercise display-mapping + mode-switch logic with no hardware."""
        monitors = [
            {
                "index": 0,
                "device_name": r"\\.\DISPLAY1",
                "friendly_name": "Simulated Display 0",
                "rect": {"x": 0, "y": 0, "width": 3840, "height": 2160},
                "primary": True,
                "device_path": r"\\?\DISPLAY#SIM0000#0",
                "hardware_id": "SIM0000",
                "source_id": 0,
                "target_id": 0,
                "adapter_id": {"low": 0, "high": 0},
                "hdr_capable": True,
                # Live link format (C++ 2026-09-26, DisplayConfig bitsPerColorChannel/colorEncoding).
                "link_bpc": 10,
                "link_color_encoding": "RGB",
                "link_connector": "DISPLAYPORT_EXTERNAL",
                "link_format_source": "displayconfig2",
                # C++ 2026-12-15 (oled-plan F-B): the driven refresh rate + what the EDID declares.
                "refresh_hz": 60.0,
                "refresh_rational": {"numerator": 60, "denominator": 1},
                "edid_luminance": {"max_nits": 1600.0, "max_frame_average_nits": 1000.0, "min_nits": 0.005},
            },
            {
                "index": 1,
                "device_name": r"\\.\DISPLAY2",
                "friendly_name": "Simulated Display 1",
                "rect": {"x": 3840, "y": 0, "width": 2560, "height": 1440},
                "primary": False,
                "device_path": r"\\?\DISPLAY#SIM0001#0",
                "hardware_id": "SIM0001",
                "source_id": 1,
                "target_id": 1,
                "adapter_id": {"low": 0, "high": 0},
                "hdr_capable": False,
                "link_bpc": 8,
                "link_color_encoding": "RGB",
                "link_connector": "HDMI",
                "link_format_source": "displayconfig2",
                "refresh_hz": 143.998,
                "refresh_rational": {"numerator": 143998, "denominator": 1000},
                # An SDR-only panel: no CTA-861.3 HDR static metadata block, so no edid_luminance.
            },
        ]
        for m in monitors:
            active = bool(self.state.hdr.get(m["index"], False))
            acm = bool(self.state.acm.get(m["index"], False))
            m["hdr_active"] = active
            # C++ 2026-09-14 (C8): ACM_SDR comes from DisplayConfig (24H2 activeColorMode WCG, older builds
            # advancedColorEnabled && !HDR); color_mode_source names the query that decided.
            m["color_space"] = "HDR" if active else ("ACM_SDR" if acm else "SDR")
            m["color_mode_source"] = "dxgi" if active else "displayconfig2"
            # What DXGI reports now (an installed HDR MHC profile would override the EDID; none in the mock).
            edid = m.get("edid_luminance") or {}
            m["dxgi_luminance"] = {
                "max_nits": float(edid.get("max_nits") or 270.0),
                "max_full_frame_nits": float(edid.get("max_frame_average_nits") or 270.0),
                "min_nits": float(edid.get("min_nits") or 0.5),
            }
        return {"available": True, "simulated": True, "count": len(monitors), "monitors": monitors}

    def handle_set_hdr(self, params: dict[str, Any]) -> DesktopLutResponse:
        if "monitor" not in params:
            return DesktopLutResponse(ok=False, error="missing parameter: monitor")
        mon = int(params["monitor"])
        if mon not in self.HDR_CAPABLE:
            return DesktopLutResponse(ok=False, error="monitor index out of range")
        capable = self.HDR_CAPABLE[mon]
        current = bool(self.state.hdr.get(mon, False))
        enable = params.get("enable")
        target = (not current) if enable is None else bool(enable)
        if target and not capable:
            return DesktopLutResponse(ok=False, error="monitor does not support HDR")
        changed = target != current
        if changed:
            self.state.hdr[mon] = target
        return self.ok(
            {
                "monitor": mon,
                "hdr_capable": capable,
                "was_active": current,
                "now_active": target,
                "changed": changed,
            }
        )

    def key(self, params: dict[str, Any]) -> str:
        """Validate monitor+mode exactly as the C++ ``ParseMonitorMode`` does (fable
        Phase 9 fidelity: the mock used to accept any monitor index / mode string,
        so a bad mapping only failed on hardware)."""
        mode = str(params["mode"])
        if mode not in ("SDR", "HDR"):
            raise _MockApiError("mode must be SDR or HDR")
        mon = int(params["monitor"])
        if mon not in self.HDR_CAPABLE:
            raise _MockApiError("monitor index out of range")
        return f"{mon}:{mode}"

    def _capture_monitor(self, mon: int, mode: str, session_id: str) -> dict[str, Any]:
        """One C++ ``CalibCapture``: the monitor's settings (both modes — MonitorSettings is per
        display) BEFORE the enter clears anything, plus the entered mode."""
        pairs = {}
        for md in ("SDR", "HDR"):
            k = f"{mon}:{md}"
            pairs[k] = {
                "mhc": deepcopy(self.state.mhc.get(k)),
                "runtime": deepcopy(self.state.runtime.get(k)),
                "layers": deepcopy(self.state.layers.get(k)),
                "fald": deepcopy(self.state.fald.get(k)),
            }
        return {
            "session_id": session_id,
            "modes": [mode],
            "captured_at": time.time(),
            "pairs": pairs,
            # the overlay flag is global, not per display; the session's first capture carries it
            "corrections_enabled": bool(self.state.corrections_enabled),
            "display": f"Simulated Display {mon}",
            "edid_id": f"SIM000{mon}",
        }

    def _restore_monitor(self, cap: dict[str, Any]) -> None:
        """C++ RestoreCapturedSettings: the captured pairs go back (never the OS HDR state — that
        is not part of MonitorSettings)."""
        for k, pair in (cap.get("pairs") or {}).items():
            for name, store in (("mhc", self.state.mhc), ("runtime", self.state.runtime),
                                ("layers", self.state.layers), ("fald", self.state.fald)):
                val = deepcopy(pair.get(name))
                if val is None:
                    store.pop(k, None)
                elif name == "layers":
                    store[k] = {n: bool(v) for n, v in val.items()
                                if n in self.LAYER_NAMES or (n == "refresh_trim" and k.endswith(":HDR"))}
                else:
                    store[k] = val

    def _capture_view(self, mon_s: str, cap: dict[str, Any]) -> dict[str, Any]:
        """A capture as calibration.status / calibration.exit report it."""
        return {
            "monitor": int(mon_s),
            "resolved_by": "device path",
            "display": cap.get("display", ""),
            "edid_id": cap.get("edid_id", ""),
            "captured_monitor": int(mon_s),
            "modes": [m for m in ("SDR", "HDR") if m in (cap.get("modes") or [])],
        }

    def _cleanup_active_gs_live(self) -> None:
        """Mirror the C++ ``CleanupActiveGsLive``: any monitor/mode with an active live-edit
        preview is reverted to its pre-begin correctionGrayscale and the session torn down.
        Called from ``calibration.exit`` / ``corrections.disable_all`` — the crash-cleanup path."""
        for st in self.state.mhc.values():
            if st.pop("gs_live_active", False):
                saved = st.pop("gs_live_saved", None)
                st["gs_preview_active"] = False
                if saved is not None:
                    st["correction_grayscale"] = saved
                else:
                    st.pop("correction_grayscale", None)

    LAYER_NAMES = ("tonemap", "desktop_gamma", "white_balance", "grayscale", "fald",
                   "bypass_3dlut", "bypass_primaries", "bypass_grayscale")
    SHADER_LAYERS = ("tonemap", "fald", "bypass_3dlut")   # no MHC re-bake (the 3D LUT bypass rides the hook config)

    def correction_grayscale_view(self, key: str) -> dict[str, Any]:
        """The ``correction_grayscale`` block C++ ``HandleStateGet`` emits on an mhc entry: the
        stored ``ApplyGrayscalePayload`` decomposition (points already luminance-scaled, deviations
        = the balance), or the identity curve the settings loader fills in. Handed back verbatim to
        ``mhc.set_correction_grayscale`` it reproduces the curve exactly."""
        cg = (self.state.mhc.get(key) or {}).get("correction_grayscale")
        if not isinstance(cg, dict) or not cg.get("points"):
            ident = _identity_correction_grayscale(key.endswith(":HDR"))
            # the same C++ bool the layers block reports as `grayscale`
            ident["enabled"] = bool((self.state.layers.get(key) or {}).get("grayscale"))
            return ident
        view = deepcopy(cg)
        view["enabled"] = bool(cg.get("enabled", True))
        view["point_count"] = int(cg.get("point_count") or len(cg["points"]))
        devs = cg.get("deviations") or {}
        view["deviations"] = {ch: list(devs.get(ch) or []) for ch in _GS_CHANNELS}
        return view

    def handle_layers_set(self, params: dict[str, Any]) -> DesktopLutResponse:
        """C++ DoLayersSet: set the given layer flags for monitor:mode; an MHC-layer change on
        an APPLIED profile re-bakes it under a new name (permutation churn — the profile_name a
        client saw before the toggle is gone, its source_file identity is not). desktop_gamma and
        tonemap are HDR-only; fald is per mode (HDR, or SDR under ACM — 2026-09-14, work guide P7)."""
        key = self.key(params)
        is_hdr = key.endswith(":HDR")
        cur = dict(self.state.layers.get(key) or {n: False for n in self.LAYER_NAMES})
        before = {**cur, "fald_params_path": str((self.state.fald.get(key) or {}).get("params_path") or "")}   # C++ LayersJson
        mhc_changed = False
        if params.get("fald") is True and not cur.get("fald"):
            # C++ DoLayersSet: switching FALD ON takes act::SetFaldEnabled's checks before anything is applied (a file
            # for the mode, a FALD panel file of the mode's transfer; the C++ also parses it and checks its lattice)
            fald_path = str((self.state.fald.get(key) or {}).get("params_path") or "")
            if not fald_path:
                return DesktopLutResponse(ok=False, error="fald needs a panel file for this mode (runtime.set_fald_params first)")
            err = _fald_file_problem(Path(fald_path), is_hdr, "the mode's panel file")
            if err:
                return DesktopLutResponse(ok=False, error=err)
        if "refresh_trim" in params:
            # C++ DoLayersSet: the refresh trim's switch, HDR only (the simulator has no trim to apply).
            if not is_hdr and bool(params["refresh_trim"]):
                return DesktopLutResponse(ok=False, error="desktop_gamma / tonemap / refresh_trim are HDR-only layers")
            if is_hdr:
                cur["refresh_trim"] = bool(params["refresh_trim"])
                before.setdefault("refresh_trim", False)   # the switch's default (off since 3.0)
        for name in self.LAYER_NAMES:
            if name in params:
                val = bool(params[name])
                if not is_hdr and name in ("desktop_gamma", "tonemap"):
                    if val:
                        return DesktopLutResponse(ok=False, error="desktop_gamma / tonemap / refresh_trim are HDR-only layers")
                    continue
                if cur.get(name) != val:
                    cur[name] = val
                    if name not in self.SHADER_LAYERS:
                        mhc_changed = True
        if "grayscale" in params and key in self.state.mhc:
            # C++ DoLayersSet writes MHCSettings::correctionGrayscale.enabled — the bit state.get
            # reports as correction_grayscale.enabled (and initLinear-fills an empty curve).
            # KNOWN DIVERGENCE kept from Phase 9 T3: the reverse direction (ApplyGrayscalePayload
            # forcing it true) is NOT mirrored onto this layer flag, because doing so trips DLC's
            # hardware-readiness neutral audit on the grayscale-wb pause/resume path — whether that
            # is a real hardware hazard is an owner question (phase-9.md §5a), not guessed here.
            entry = self.state.mhc[key]
            cg = entry.get("correction_grayscale")
            if not isinstance(cg, dict) or not cg.get("points"):
                cg = entry["correction_grayscale"] = _identity_correction_grayscale(is_hdr)
            cg["enabled"] = bool(params["grayscale"])
        self.state.layers[key] = cur
        entry = self.state.mhc.get(key) or {}
        regenerated = False
        if mhc_changed and entry.get("applied") and entry.get("profile_name"):
            entry["profile_name"] = f"DesktopLUT-sim-{key.replace(':', '-')}-perm{self.state.command_count}.icm"
            regenerated = True
        after = {**cur, "fald_params_path": before["fald_params_path"]}
        return self.ok({"monitor_mode": key, "before": before, "after": after,
                        "regenerated": regenerated, "profile_name": entry.get("profile_name")})

    # -- DWM-hook LUT routing (C++ HandleStateGet "hook" + DoHookSetRouting) ------------------
    def hook_view(self) -> dict[str, Any]:
        """The ``hook`` object of ``state.get``: one DWM overlay context per simulated monitor.
        Twins (``hook_twins``) report ``order`` until a swap/assign pins them; ``needs_check``
        follows the C++ rule — an order/pinned entry that is not confirmed, or a stale session.
        A CROSSED assignment is deliberately invisible here (the entries still claim their own
        monitor): the routing file cannot know which physical panel a context paints, so the
        report is identical either way — exactly the 2026-09-03 failure mode."""
        st = self.state
        view: dict[str, Any] = {"active": True, "needs_check": False,
                                "fald_panels": [],
                                # C++ BuildHookStateJson: the simulated Windows runs the verified dwmcore
                                "dwmcore": {"version": "10.0.26100.9168", "verified_up_to": "10.0.26100.9168",
                                            "tested": True, "verdict": "verified",
                                            "preflight": {"ran": True, "ok": True, "missing": []}}}
        if not st.hook_routing_present:
            return view
        entries = []
        for m in self.query_monitors()["monitors"]:
            idx = int(m["index"])
            twin = st.hook_twins and idx in (0, 1)
            method = ("pinned" if st.hook_pinned else "order") if twin else "unique"
            entries.append({"ctx": f"0x{0x1F3A0000 + idx:X}", "left": int(m["rect"]["x"]),
                            "top": int(m["rect"]["y"]), "method": method, "monitor": idx})
        stale = False
        ambiguous = any(e["method"] in ("order", "pinned") for e in entries)
        view["needs_check"] = bool(stale or (ambiguous and not st.hook_confirmed))
        view["routing"] = {"session": st.hook_session, "stale": stale,
                           "confirmed": bool(st.hook_confirmed), "entries": entries}
        return view

    def handle_hook_set_routing(self, params: dict[str, Any]) -> DesktopLutResponse:
        """C++ DoHookSetRouting: ``swap`` trades the calibrated monitor's position with its
        single same-size/same-bpc twin and re-injects (the DLL then honours the PINNED file);
        ``confirm`` marks the assignment meter-verified without re-injecting; ``clear``
        deletes the file and re-injects (a fresh roll); ``assign`` pins explicit entries."""
        st = self.state
        action = str(params.get("action") or "")
        if action == "confirm":
            if not st.hook_routing_present:
                return DesktopLutResponse(ok=False, error="no hook routing to confirm")
            st.hook_confirmed = True
            return self.ok({"hook": self.hook_view(), "reinjected": False})
        if action == "swap":
            if "monitor" not in params:
                return DesktopLutResponse(ok=False, error="missing parameter: monitor")
            mon = int(params["monitor"])
            if mon not in self.HDR_CAPABLE:
                return DesktopLutResponse(ok=False, error="monitor index out of range")
            if not (st.hook_twins and mon in (0, 1)):
                return DesktopLutResponse(
                    ok=False, error=f"monitor {mon} has no single same-size/same-bpc twin to swap with")
            # The swap moves the crossed pairing to the other pairing: the DLL now paints the
            # calibrated monitor's cube on the panel the previous roll gave the twin.
            st.hook_routing_crossed = not st.hook_routing_crossed
            st.hook_pinned = True
            st.hook_confirmed = False
            return self.ok({"hook": self.hook_view(), "reinjected": True})
        if action == "clear":
            st.hook_routing_present = True
            st.hook_pinned = False
            st.hook_confirmed = False
            st.hook_routing_crossed = False    # deterministic "fresh roll" for the simulator
            return self.ok({"hook": self.hook_view(), "reinjected": True})
        if action == "assign":
            entries = params.get("entries")
            if not isinstance(entries, list) or not entries:
                return DesktopLutResponse(ok=False, error="missing parameter: entries")
            for e in entries:
                if not isinstance(e, dict) or not all(k in e for k in ("ctx", "left", "top")):
                    return DesktopLutResponse(ok=False, error="entries must be [{ctx, left, top}]")
            st.hook_routing_present = True
            st.hook_pinned = True
            st.hook_confirmed = False
            return self.ok({"hook": self.hook_view(), "reinjected": True})
        if action == "identify":
            st.hook_routing_present = True
            st.hook_confirmed = True
            return self.ok({"hook": self.hook_view(), "reinjected": False})
        return DesktopLutResponse(ok=False, error="action must be swap, confirm, clear, assign or identify")

    def handle_calibration(self, method: str, params: dict[str, Any]) -> DesktopLutResponse:
        if method == "calibration.status":
            now = time.time()
            captures = []
            for mon_s, cap in sorted(self.state.snapshots.items()):
                view = self._capture_view(mon_s, cap)
                view["age_s"] = max(0.0, now - float(cap.get("captured_at") or now))
                captures.append(view)
            return self.ok({"active": self.state.calibration_mode is not None,
                            "state": deepcopy(self.state.calibration_mode),
                            "captures": captures,
                            "desktop_gamma_sdr_white_pending": []})
        if method == "calibration.enter":
            key = self.key(params)  # C++ ParseMonitorMode: validate monitor index + mode vocabulary
            mon = int(params["monitor"])
            mode = str(params["mode"]).upper()
            # Mirrors the C++ snapshot store (src/calib_snapshot.h): the FIRST capture of a display
            # wins for the whole session. A RE-enter while the store still holds this monitor — the
            # crashed-run case, where it is already cleared — keeps the original and only adds the
            # mode, so exit(restore_snapshot=True) still returns the user's pre-run setup. The store
            # is NOT dropped on a "fresh" enter (a thrown enter keeps its capture); only exit drops it.
            cap = self.state.snapshots.get(str(mon))
            snapshot_retained = cap is not None
            if cap is not None:
                if mode not in cap["modes"]:
                    cap["modes"].append(mode)
                snapshot_id = str(cap.get("session_id"))
            else:
                others = list(self.state.snapshots.values())
                snapshot_id = (str(others[0].get("session_id")) if others
                               else f"snapshot-{self.state.command_count}")
                self.state.snapshots[str(mon)] = self._capture_monitor(mon, mode, snapshot_id)
            self.state.corrections_enabled = False
            # C++ DoEnterNeutral clears ONLY the calibrated mode:monitor pair's layers.
            # Other pairs are preserved — the mock used to clear everything (and old C++
            # builds cleared both modes of the monitor), which permanently dropped the
            # non-calibrated mode's runtime cube on the apply path (exit without restore):
            # the 2026-08-14 HDR run lost the user's SDR cube exactly this way.
            self.state.mhc.pop(key, None)
            self.state.runtime.pop(key, None)
            # C++ clears WB/GS/DG + tonemap for the pair (the capture above keeps the user's)
            self.state.layers[key] = {n: False for n in self.LAYER_NAMES}
            self.state.calibration_mode = {
                "active": True,
                "snapshot_id": snapshot_id,
                "monitor": params["monitor"],
                "mode": mode,
                "dummy_icc_path": params["dummy_icc_path"],
                "reason": params.get("reason", ""),
                "corrections_reset": True,
            }
            # snapshot_retained / identity_profile are RESULT-only fields: the C++
            # calibration_mode block in state.get / calibration.status does not carry them.
            entered = deepcopy(self.state.calibration_mode)
            entered["snapshot_retained"] = snapshot_retained
            entered["identity_profile"] = ""
            return self.ok(entered)
        if method == "calibration.exit":
            # C++ DoExitCalibration refuses a key it does not read (or a non-boolean
            # restore_snapshot) BEFORE anything changes: every exit drops the captures, so a
            # misspelt `restore` used to exit unrestored and lose the user's pre-run setup.
            unknown = [k for k in params if k != "restore_snapshot"]
            if unknown:
                return DesktopLutResponse(
                    ok=False, error=f"calibration.exit: unknown parameter '{unknown[0] or '(empty key)'}' "
                                    "(the only parameter is restore_snapshot); nothing was changed")
            if "restore_snapshot" in params and not isinstance(params["restore_snapshot"], bool):
                return DesktopLutResponse(
                    ok=False, error="calibration.exit: restore_snapshot must be true or false; nothing was changed")
            # Then CleanupActiveGsLive() runs unconditionally — an orphaned live-edit preview
            # (client died between begin and commit) is reverted to its pre-begin correction so
            # it can't leak past the run (fable Phase 7a fidelity).
            self._cleanup_active_gs_live()
            restore = bool(params.get("restore_snapshot", False))
            restored_monitors: list[dict[str, Any]] = []
            session_id = None
            if restore and self.state.snapshots:
                first = True
                for mon_s, cap in sorted(self.state.snapshots.items()):
                    # C++ PlanCalibModeRestore per ENTERED mode, judged before the settings copy:
                    # reinstall the captured MHC, else swap a live one for the identity profile.
                    mhc_ops = []
                    for md in ("SDR", "HDR"):
                        if md not in (cap.get("modes") or []):
                            continue
                        k = f"{mon_s}:{md}"
                        captured = ((cap.get("pairs") or {}).get(k) or {}).get("mhc") or {}
                        live_now = self.state.mhc.get(k) or {}
                        action = ("reinstall" if captured.get("applied")
                                  else "identity_swap" if live_now.get("profile_name") else "none")
                        mhc_ops.append({"mode": md, "action": action, "ok": True})
                    self._restore_monitor(cap)
                    if first:
                        self.state.corrections_enabled = bool(cap.get("corrections_enabled", True))
                        session_id = cap.get("session_id")
                        first = False
                    restored_monitors.append({**self._capture_view(mon_s, cap), "mhc": mhc_ops})
            # The session is over either way — the captures go with it (the C++ always clears the
            # store), so a later exit(restore) with no session behind it restores NOTHING rather
            # than a previous run's pre-run state (the 2026-09-27 `3dlut-only --abort` bug).
            self.state.snapshots = {}
            self.state.calibration_mode = None
            # C++ DoExitCalibration result shape: {active, restored, restored_monitors, unrestored}.
            # The mock's displays never disconnect, so nothing is ever unrestored here.
            out: dict[str, Any] = {"active": False, "restored": bool(restored_monitors),
                                   "restored_monitors": restored_monitors, "unrestored": []}
            if session_id:
                out["snapshot_id"] = session_id
            return self.ok(out)
        return DesktopLutResponse(ok=False, error=f"unknown method: {method}")

    def handle_mhc(self, method: str, params: dict[str, Any]) -> DesktopLutResponse:
        key = self.key(params)
        state = self.state.mhc.setdefault(key, {})
        if method == "mhc.set_primaries":
            state["primaries"] = deepcopy(params["primaries"])
        elif method == "mhc.set_white":
            state["white"] = {"x": params["x"], "y": params["y"]}
        elif method == "mhc.set_base_grayscale":
            # C++ validates the payload exactly like the correction slot (ipc_grayscale.h).
            try:
                stored_gs = _apply_grayscale_payload(state.get("base_grayscale"), params, is_hdr=key.endswith(":HDR"))
            except GrayscalePayloadError as e:
                return DesktopLutResponse(ok=False, error=str(e))
            state["base_grayscale"] = {
                "point_count": stored_gs["point_count"],
                "points": deepcopy(params.get("points", [])),
                "deviations": deepcopy(params.get("deviations", {})),
            }
            return self.ok({"monitor_mode": key, "point_count": stored_gs["point_count"],
                            "mhc": deepcopy(self.state.mhc.get(key, {}))})
        elif method == "mhc.set_base_lut":
            # Full-resolution 1D .cube import (HDR base EOTF). Takes precedence over the 32-point
            # base_grayscale at bake time, mirroring DesktopLUT's BuildMHC2Params. The C++
            # validates up-front (existence + Load1DCubeLUT) so a malformed cube fails HERE with
            # a clear error, not silently at apply time — mirror both checks (fable Phase 9;
            # catches phantom-path bugs like the Phase 5 cwd-as-cube class under --simulate).
            cube = str(params.get("cube_path") or "")
            if not cube:
                return DesktopLutResponse(ok=False, error="missing parameter: cube_path")
            cube_file = Path(cube)
            if not cube_file.exists():
                return DesktopLutResponse(ok=False, error="cube_path does not exist")
            if not cube_file.is_file():
                return DesktopLutResponse(ok=False, error="cube_path is not a file")
            try:
                head = cube_file.read_text(encoding="utf-8", errors="replace")[:4096]
            except OSError:
                head = ""
            is_1d = "LUT_1D_SIZE" in head and "LUT_3D_SIZE" not in head
            if not is_1d and "LUT_3D_SIZE" not in head:
                # C++ Load1DCubeLUT also accepts headerless 1D cubes containing >= 2 RGB float triplets.
                triplets = 0
                for ln in head.splitlines():
                    s = ln.strip()
                    if not s or s.startswith("#") or s.upper().startswith(("TITLE", "DOMAIN_")):
                        continue
                    parts = s.split()
                    if len(parts) == 3:
                        try:
                            vals = [float(x) for x in parts]
                        except ValueError:
                            triplets = 0
                            break
                        if all(math.isfinite(x) for x in vals):
                            triplets += 1
                            continue
                    triplets = 0
                    break
                is_1d = triplets >= 2
            if not is_1d:
                return DesktopLutResponse(ok=False, error="cube_path is not a valid 1D .cube LUT")
            state["base_lut"] = {
                "cube_path": params.get("cube_path"),
                "peak_nits": params.get("peak_nits"),
            }
        elif method == "mhc.set_correction_grayscale":
            # C++ DoMhcSetGrayscale -> ApplyGrayscalePayload (enabled forced true)
            try:
                stored_gs = _apply_grayscale_payload(
                    state.get("correction_grayscale"), params, is_hdr=key.endswith(":HDR"))
            except GrayscalePayloadError as e:
                return DesktopLutResponse(ok=False, error=str(e))
            state["correction_grayscale"] = stored_gs
            return self.ok({"monitor_mode": key, "point_count": stored_gs["point_count"],
                            "mhc": deepcopy(self.state.mhc.get(key, {}))})
        elif method == "mhc.grayscale_live_begin":
            # Engage the live-edit preview (the editor's "Edit Points"): the correction GS now
            # stacks on top of MHC+3D-LUT and is measurable. No bake yet. Mirrors the C++
            # DoGrayscaleLiveBegin contract (fable Phase 7a): the PRE-BEGIN correctionGrayscale
            # is snapshotted (savedCorrectionGs) so cancel can restore the user's prior
            # correction, and the live-session marker gates set_live/commit/cancel semantics.
            # C++ errors if a session is already active (ipc_server.cpp:1133) — mirror it so the
            # SIGKILL-then-re-run orphaned-preview corner is testable.
            if state.get("gs_live_active"):
                return DesktopLutResponse(
                    ok=False, error="grayscale live preview already active for this monitor/mode")
            # C++ BeginMhcPreview (mhc_preview.h): the preview IS the profile the commit installs (an
            # identity profile on scanout while the overlay applies it), so the mode needs one installed.
            if not state.get("profile_name"):
                return DesktopLutResponse(
                    ok=False, error="live preview unavailable: No MHC profile installed for this mode")
            state["gs_preview_active"] = True
            state["gs_live_active"] = True
            state["gs_live_saved"] = deepcopy(state.get("correction_grayscale"))
            # C++ DoGrayscaleLiveBegin result shape: {monitor_mode, preview:true}.
            return self.ok({"monitor_mode": key, "preview": True,
                            "mhc": deepcopy(self.state.mhc.get(key, {}))})
        elif method == "mhc.grayscale_set_live":
            # C++ DoGrayscaleSetLive errors without an active begin.
            if not state.get("gs_live_active"):
                return DesktopLutResponse(
                    ok=False, error="no active grayscale live preview (call mhc.grayscale_live_begin first)")
            gs = params.get("grayscale", {})
            # C++ DoGrayscaleSetLive -> ApplyGrayscalePayload: the decomposed editor sliders
            # (luminance[] = the common/main slider, rgb{r,g,b} = the balance strips) are
            # authoritative when present — luminance scales the STORED points curve (what the
            # editor's main slider shows) and rgb lands on the deviations. A synthetic panel reads
            # the curve the way the shader does: channel output = points[i] * deviations[c][i] at
            # slot input (i/(N-1))**2 (SDR) or i/(N-1) (HDR).
            try:
                state["correction_grayscale"] = _apply_grayscale_payload(
                    state.get("correction_grayscale"), gs if isinstance(gs, dict) else {},
                    is_hdr=key.endswith(":HDR"))
            except GrayscalePayloadError as e:
                return DesktopLutResponse(ok=False, error=str(e))
            state["gs_preview_active"] = True
        elif method == "mhc.grayscale_commit":
            # The editor's "OK": bake correctionGrayscale into the ICM, leave it toggled on.
            # C++ DoGrayscaleCommit pops the GsLiveState (savedCorrectionGs is GONE — a later
            # cancel is a tolerated NO-OP) and returns baked:false when there was no live session
            # (e.g. DesktopLUT restarted mid-run) so the caller can detect a lost bake.
            state["gs_preview_active"] = False
            baked = bool(state.pop("gs_live_active", False))
            if baked:
                state.pop("gs_live_saved", None)
                state["gs_committed"] = True
                state["applied"] = True
            return self.ok({"monitor_mode": key, "baked": baked,
                            "mhc": deepcopy(self.state.mhc.get(key, {}))})
        elif method == "mhc.grayscale_cancel":
            # C++ DoGrayscaleCancel: restore the PRE-BEGIN correctionGrayscale (the user's
            # prior correction, not bare identity) and tear down the preview; a cancel with
            # no live session (incl. after a commit) is a tolerated no-op returning canceled:false.
            state["gs_preview_active"] = False
            canceled = bool(state.pop("gs_live_active", False))
            if canceled:
                saved = state.pop("gs_live_saved", None)
                if saved is not None:
                    state["correction_grayscale"] = saved
                else:
                    state.pop("correction_grayscale", None)
            return self.ok({"monitor_mode": key, "canceled": canceled,
                            "mhc": deepcopy(self.state.mhc.get(key, {}))})
        elif method == "mhc.apply":
            # C++ DoMhcApply bakes + installs and reports the profile name inside the mhc
            # object ({applied:true, profile_name}). Carry a simulated name so the DLC-side
            # profile_name plumbing is exercised under --simulate (fable Phase 9).
            # A pipe apply makes the whole profile live: the pair's MHC stage bypasses go.
            layers = self.state.layers.setdefault(key, {n: False for n in self.LAYER_NAMES})
            layers["bypass_primaries"] = layers["bypass_grayscale"] = False
            state["applied"] = True
            state.setdefault("profile_name", f"DesktopLUT-sim-{key.replace(':', '-')}.icm")
        elif method == "mhc.remove":
            had_profile = bool((self.state.mhc.pop(key, None) or {}).get("profile_name"))
            # C++ DoMhcRemove swaps in the identity MHC2 profile before disassociating the real one.
            ident = f"DesktopLUT_Mon{key.split(':')[0]}_{key.split(':')[1]}_Identity.icm" if had_profile else ""
            return self.ok({"monitor_mode": key, "removed": True, "identity_profile": ident})
        else:
            return DesktopLutResponse(ok=False, error=f"unknown method: {method}")
        return self.ok({"monitor_mode": key, "mhc": deepcopy(self.state.mhc.get(key, {}))})

    def handle_fald(self, method: str, key: str, params: dict[str, Any]) -> DesktopLutResponse:
        """C++ DoSetFaldParams / DoFaldDebug / DoFaldDump — per mode since 2026-09-14 (work guide P7)."""
        is_hdr = key.endswith(":HDR")
        fs = self.state.fald.setdefault(key, {})
        if method == "runtime.set_fald_params":
            # params_path "" = clear the mode's file and switch its layer off (C++ act::ClearFaldPanelFile's path).
            if params.get("params_path") == "":
                fs.pop("params_path", None)
                if key in self.state.layers:
                    self.state.layers[key] = {**self.state.layers[key], "fald": False}
                return self.ok({"monitor_mode": key, "params_path": "", "transfer": "none",
                                "hook_delivery": "none", "hook_gen": 0, "cleared": True})
            # the file must exist and not be a directory, and be a FALD panel file whose transfer matches the mode
            # (FLD1/FLD2 = PQ = HDR; FLD3/FLD4 word 40 1 = gamma = SDR under ACM). The C++ also parses the whole file
            # and checks its lattice against the display (the mock has neither: it reads the header only).
            path = str(params.get("params_path") or "")
            if not path:
                return DesktopLutResponse(ok=False, error="missing parameter: params_path")
            if not Path(path).is_file():
                return DesktopLutResponse(ok=False, error="params_path is not a file")
            err = _fald_file_problem(Path(path), is_hdr, "params_path")
            if err:
                return DesktopLutResponse(ok=False, error=err)
            transfer = _fald_file_transfer(Path(path))
            fs["params_path"] = path
            return self.ok({"monitor_mode": key, "params_path": path, "transfer": transfer,
                            "hook_delivery": "none", "hook_gen": 0})
        if method == "runtime.fald_debug":
            mode = params.get("debug_mode"); ped = params.get("ped_mode")
            if not isinstance(mode, (int, float)) and not isinstance(ped, (int, float)):
                return DesktopLutResponse(ok=False, error="missing parameter: debug_mode (0..9) or ped_mode (0|1)")
            if isinstance(mode, (int, float)):
                fs["debug_mode"] = int(min(9, max(0, mode)))
            if isinstance(ped, (int, float)):
                fs["ped_mode"] = 1 if ped >= 0.5 else 0      # persisted in the real app (the GUI checkbox)
            return self.ok({"monitor_mode": key, "debug_mode": fs.get("debug_mode", 0), "ped_mode": fs.get("ped_mode", 0),
                            "ped_colour_in_file": False})      # mock: no panel file is ever parsed
        if method == "runtime.fald_temporal":
            # C++ DoFaldTemporal: LED lag, 0 off / 3 the panel clock, persisted per mode; refusals word for word (the
            # first-order modes 1 / 2 with their tau / delay and the plain-mean parity -2 were removed 2026-11-12)
            for gone in ("tau_rise_ms", "tau_fall_ms", "delay_frames"):
                if gone in params:
                    return DesktopLutResponse(ok=False, error=f"{gone} was removed with temporal modes 1 / 2 (only 0 off and 3 panel clock remain)")
            tm = params.get("temporal_mode"); cl = params.get("closure"); pa = params.get("parity")
            num = lambda v: isinstance(v, (int, float)) and not isinstance(v, bool)
            if not (num(tm) or num(cl) or num(pa)):
                return DesktopLutResponse(ok=False, error="missing parameter: temporal_mode (0|3), closure (0.05..1) or parity (-1|0|1)")
            if num(tm) and tm not in (0, 3):
                return DesktopLutResponse(ok=False, error="temporal_mode must be 0 (off) or 3 (panel clock)")
            if num(cl) and not (0.05 <= cl <= 1.0):
                return DesktopLutResponse(ok=False, error="closure must be 0.05..1")
            if num(pa) and pa not in (-1, 0, 1):
                return DesktopLutResponse(ok=False, error="parity must be -1 (unknown), 0 or 1")
            if num(tm):
                fs["temporal_mode"] = int(tm)
            if num(cl):
                fs["closure"] = float(cl)
            if num(pa):
                fs["parity"] = int(pa)
            from dlc.fald.paneltime import MODE_PANEL, settle_refreshes
            mode_now = int(fs.get("temporal_mode", 0)); closure = float(fs.get("closure", 0.72))
            settle = settle_refreshes(closure) if mode_now == MODE_PANEL else 0
            return self.ok({"monitor_mode": key, "temporal_mode": mode_now, "closure": closure, "parity": int(fs.get("parity", -1)),
                            "settle_frames_60hz": settle})
        if method == "runtime.fald_starfield":
            # C++ DoFaldStarfield (2026-09-19, work guide S1): starfield balancing, partial updates, persisted per mode.
            # Everything is validated before anything is stored; refusals word for word, in the C++ order.
            num = lambda v: isinstance(v, (int, float)) and not isinstance(v, bool) and math.isfinite(v)
            en, au = params.get("enabled"), params.get("auto")
            if "enabled" in params and not isinstance(en, bool):
                return DesktopLutResponse(ok=False, error="enabled must be a boolean")
            if "auto" in params and not isinstance(au, bool):
                return DesktopLutResponse(ok=False, error="auto must be a boolean")
            if "lift" in params:                    # retired 2026-10-26: refused, never silently ignored
                return DesktopLutResponse(ok=False, error="lift was retired: the starfield only pulls peaks down")
            given: dict[str, Any] = {}
            for name, (lo, hi, integer, text) in _FALD_STAR_KEYS.items():
                v = params.get(name)
                if v is None:
                    continue
                if not num(v) or not (lo <= v <= hi) or (integer and v != int(v)):
                    return DesktopLutResponse(ok=False, error=text)
                given[name] = int(v) if integer else float(v)
            if "enabled" not in params and "auto" not in params and not given:
                return DesktopLutResponse(ok=False, error="missing parameter: enabled, even, target_gain, target_sigma, keep_nits, even_reach, cap_nits, "
                                                          "strength, area_lo, area_hi, peak_hi, reach, nb_lo, nb_hi or auto")
            governed = any(k in given for k in _FALD_STAR_GOVERNED)
            if au and governed:
                return DesktopLutResponse(ok=False, error="auto cannot be combined with keep_nits, even_reach, area_lo, area_hi or reach")
            st = _fald_star(fs)
            if governed:                            # a client older than AUTO keeps its numbers: CUSTOM
                st["auto"] = False
            elif au is not None and au != st["auto"]:
                # C++ act::SetFaldStarAuto: AUTO overwrites no stored number; CUSTOM starts from AUTO's while they are v1's
                st["auto"] = au
                if not au and all(abs(st[k] - _FALD_STAR_DEFAULTS[k]) <= 1e-3 for k in _FALD_STAR_GOVERNED):   # FaldStarIsV1Defaults
                    res = _fald_star_resolved(str(fs.get("params_path") or ""))
                    if res is not None:
                        st.update({k: res[k] for k in _FALD_STAR_GOVERNED})
            st.update(given)
            if "enabled" in params:
                st["enabled"] = en
            if st["area_hi"] < st["area_lo"]:       # the pairs stay ordered after a partial update (the stored partner counts)
                return DesktopLutResponse(ok=False, error="area_hi must be >= area_lo")
            if st["nb_hi"] < st["nb_lo"]:
                return DesktopLutResponse(ok=False, error="nb_hi must be >= nb_lo")
            fs["star"] = st
            return self.ok({"monitor_mode": key, **_fald_star(fs)})
        if method == "runtime.fald_dump":
            d = str(params.get("dir") or "")
            if not d:
                return DesktopLutResponse(ok=False, error="missing parameter: dir")
            if not Path(d).is_dir():
                return DesktopLutResponse(ok=False, error="dir does not exist")
            live_hdr = bool(self.state.hdr.get(int(params["monitor"]), False))
            if live_hdr != is_hdr:   # C++: the dump is of the layer that runs, i.e. the live mode
                return DesktopLutResponse(ok=False, error=f"monitor is in {'HDR' if live_hdr else 'SDR'}, "
                                                          f"not {'HDR' if is_hdr else 'SDR'}")
            return self.ok({"monitor_mode": key, "dir": d, "note": "mock: no render thread; nothing is written"})
        return DesktopLutResponse(ok=False, error=f"unknown method: {method}")

    def handle_runtime(self, method: str, params: dict[str, Any]) -> DesktopLutResponse:
        key = self.key(params)
        if method.startswith("runtime.fald_") or method == "runtime.set_fald_params":
            return self.handle_fald(method, key, params)       # C++: FaldSettings, not a runtime entry
        state = self.state.runtime.setdefault(key, {})
        if method == "runtime.set_3dlut":
            # C++ DoSet3dlut rejects a nonexistent cube_path up-front — mirror it so a
            # phantom path fails under --simulate too, not just on hardware (fable Phase 9).
            cube = str(params["cube_path"] or "")
            if not cube:
                return DesktopLutResponse(ok=False, error="missing parameter: cube_path")
            if not Path(cube).exists():
                return DesktopLutResponse(ok=False, error="cube_path does not exist")
            if not Path(cube).is_file():
                return DesktopLutResponse(ok=False, error="cube_path is not a file")
            state["cube_path"] = params["cube_path"]
            # A pipe apply makes its cube live: the pair's 3D LUT bypass goes.
            self.state.layers.setdefault(key, {n: False for n in self.LAYER_NAMES})["bypass_3dlut"] = False
        elif method == "runtime.clear_3dlut":
            state.pop("cube_path", None)
        elif method == "runtime.set_grayscale_tweak":
            tweak = params.get("grayscale_tweak", {})
            try:   # C++ validates it like every grayscale payload (ipc_grayscale.h)
                _apply_grayscale_payload(None, tweak if isinstance(tweak, dict) else {},
                                         is_hdr=key.endswith(":HDR"))
            except GrayscalePayloadError as e:
                return DesktopLutResponse(ok=False, error=str(e))
            state["grayscale_tweak"] = deepcopy(tweak)
        elif method == "runtime.disable_grayscale_tweak":
            state.pop("grayscale_tweak", None)
        else:
            return DesktopLutResponse(ok=False, error=f"unknown method: {method}")
        return self.ok({"monitor_mode": key, "runtime": deepcopy(self.state.runtime.get(key, {}))})


class LegacySnapshotMockServer(MockDesktopLutServer):
    """DesktopLUT as it was BEFORE the per-display snapshot store (the deployed builds up to the
    2026-09-27 fix; C++ ca43c39): so DLC can be pinned against the server users actually run until
    they update.

    * ONE snapshot slot, overwritten on EVERY ``calibration.enter`` (a re-enter over a crashed run
      captures the already-cleared display) and NEVER cleared — ``exit(restore_snapshot=True)``
      restores it whenever one was ever taken, session or not (the ``3dlut-only --abort`` bug);
    * the slot remembers ONE mode (the last entered);
    * ``calibration.enter`` has no ``snapshot_retained``; ``calibration.status`` no ``captures``;
      ``calibration.exit`` answers only ``{active, restored}``;
    * ``state.get`` has no ``contract_version`` and no mhc ``correction_grayscale``.
    """

    def __init__(self) -> None:
        super().__init__()
        self.legacy_slot: dict[str, Any] | None = None

    def handle(self, command: DesktopLutCommand) -> DesktopLutResponse:
        response = super().handle(command)
        if command.method == "state.get" and response.ok and isinstance(response.result, dict):
            response.result.pop("contract_version", None)
            for entry in (response.result.get("mhc") or {}).values():
                if isinstance(entry, dict):
                    entry.pop("correction_grayscale", None)
        return response

    def handle_calibration(self, method: str, params: dict[str, Any]) -> DesktopLutResponse:
        if method == "calibration.status":
            return self.ok({"active": self.state.calibration_mode is not None,
                            "state": deepcopy(self.state.calibration_mode)})
        if method == "calibration.enter":
            key = self.key(params)
            mon = int(params["monitor"])
            mode = str(params["mode"]).upper()
            self.legacy_slot = self._capture_monitor(mon, mode, "calib-snapshot")   # overwritten, always
            self.legacy_slot["monitor"] = mon
            self.state.corrections_enabled = False
            self.state.mhc.pop(key, None)
            self.state.runtime.pop(key, None)
            self.state.layers[key] = {n: False for n in self.LAYER_NAMES}
            self.state.calibration_mode = {
                "active": True, "snapshot_id": "calib-snapshot", "monitor": params["monitor"], "mode": mode,
                "dummy_icc_path": params["dummy_icc_path"], "reason": params.get("reason", ""),
                "corrections_reset": True,
            }
            return self.ok({**deepcopy(self.state.calibration_mode), "identity_profile": ""})
        if method == "calibration.exit":
            self._cleanup_active_gs_live()
            restored = False
            if bool(params.get("restore_snapshot", False)) and self.legacy_slot is not None:
                self._restore_monitor(self.legacy_slot)
                self.state.corrections_enabled = bool(self.legacy_slot.get("corrections_enabled", True))
                restored = True     # the slot is NOT cleared: the next exit(restore) restores it again
            self.state.calibration_mode = None
            return self.ok({"active": False, "restored": restored})
        return DesktopLutResponse(ok=False, error=f"unknown method: {method}")


class MockDesktopLutTransport:
    def __init__(self, server: MockDesktopLutServer | None = None) -> None:
        self.server = server or MockDesktopLutServer()
        self.requests: list[DesktopLutCommand] = []

    def request(self, command: DesktopLutCommand) -> DesktopLutResponse:
        self.requests.append(command)
        return self.server.handle(command)

    # Test-settable hook-routing knobs (see MockDesktopLutState): ``hook_twins`` makes the
    # first two monitors an order-matched twin pair; ``hook_routing_crossed`` is the coin
    # toss landing the calibrated monitor's cube on the twin. A synthetic panel that wants
    # to model the 2026-09-03 failure reads these to decide whether the cube reaches the
    # measured patch; a swap flips ``hook_routing_crossed``.
    @property
    def hook_twins(self) -> bool:
        return self.server.state.hook_twins

    @hook_twins.setter
    def hook_twins(self, value: bool) -> None:
        self.server.state.hook_twins = bool(value)

    @property
    def hook_routing_crossed(self) -> bool:
        return self.server.state.hook_routing_crossed

    @hook_routing_crossed.setter
    def hook_routing_crossed(self, value: bool) -> None:
        self.server.state.hook_routing_crossed = bool(value)
