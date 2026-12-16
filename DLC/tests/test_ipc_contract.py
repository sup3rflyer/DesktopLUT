"""Fable Phase 9 — the DesktopLUT IPC wire contract, pinned three ways.

1. **mock ⇄ spec**: every advertised method is served by the in-process simulator,
   and each response carries at least the spec's declared result keys (the mock may
   add simulated extras — DLC must never rely on a key the spec doesn't declare).
2. **spec ⇄ C++** (static, skips when the C++ tree isn't checked out alongside):
   every advertised method has a Dispatch handler (Phase 7a's existence pin), every
   C++-handled method is advertised (the reverse — a server method DLC's spec doesn't
   know about is contract drift), and each handler's ``result.set("...")`` keys cover
   the spec's declared result keys (shape conformance, the deepest check possible
   without a Windows build).
3. **behavioural fidelity pins** for semantics a ``--simulate`` run's correctness
   depends on: verify_mhc requires an APPLIED profile, cube paths are validated
   server-side, monitor/mode vocabulary is enforced, the re-enter snapshot hazard,
   and the contract-version handshake.
"""

from __future__ import annotations

import re
from argparse import Namespace
from pathlib import Path

import pytest

from dlc.controller import CalibrationController
from dlc.desktoplut_api_spec import build_desktoplut_api_spec
from dlc.desktoplut_client import (
    CONTRACT_VERSION,
    DesktopLutApiError,
    DesktopLutClient,
    DesktopLutCommand,
    contract_version_mismatch,
)
from dlc.desktoplut_mock import MockDesktopLutServer, MockDesktopLutTransport

CPP_SERVER = Path(__file__).resolve().parents[1].parent / "src" / "desktoplut_ipc_server.cpp"

# Spec result keys the C++ does not emit yet — each entry is a DESKTOPLUT TICKET
# (docs/audits/fable/phase-9.md §5). Remove the entry when the C++ lands it, so this
# test starts enforcing it. Empty since T1 landed (contract_version): every advertised
# result key is now actually emitted, and a new spec key without a C++ handler fails.
CPP_TICKETED_RESULT_KEYS: dict[str, set[str]] = {}


def _spec_methods() -> dict[str, dict]:
    return {m["method"]: m for m in build_desktoplut_api_spec()["methods"]}


def _write_1d_cube(path: Path) -> Path:
    path.write_text("LUT_1D_SIZE 2\n0 0 0\n1 1 1\n", encoding="utf-8")
    return path


def _write_fald_panel(path: Path, transfer: str, boost_steps: int = 0) -> Path:
    """A header-only stand-in for a FALD panel file: the mock (like the C++ set_fald_params peek) reads only
    the magic + FLD3 word 40 (+ FLD4 word 48). 'pq' -> FLD1, 'gamma' -> FLD3 with transfer 1 / sdr_gamma 2.27;
    boost_steps > 0 -> FLD4 (the 48 FLD3 words + the boost block's step count) with that transfer."""
    import struct
    if boost_steps:
        code, gamma = (1, 2.27) if transfer == "gamma" else (0, 0.0)
        path.write_bytes(struct.pack("<I", 0x464C4434) + bytes(39 * 4) + struct.pack("<If", code, gamma) + bytes(6 * 4)
                         + struct.pack("<I", boost_steps) + bytes(55 * 4))
    elif transfer == "pq":
        path.write_bytes(struct.pack("<I", 0x464C4431) + bytes(31 * 4))
    else:
        path.write_bytes(struct.pack("<I", 0x464C4433) + bytes(39 * 4) + struct.pack("<If", 1, 2.27) + bytes(6 * 4))
    return path


def _write_3d_cube(path: Path) -> Path:
    path.write_text('TITLE "sim"\nLUT_3D_SIZE 2\n' + "0 0 0\n" * 8, encoding="utf-8")
    return path


# --------------------------------------------------------------------------
# 1. mock ⇄ spec: every advertised method served, response shape ⊇ spec shape
# --------------------------------------------------------------------------
def test_mock_serves_every_spec_method_with_spec_result_shape(tmp_path):
    """Drives all advertised methods against the simulator in one realistic order and
    asserts each ok-response carries at least the spec's declared result keys."""
    client = DesktopLutClient(transport=MockDesktopLutTransport())
    cube_1d = _write_1d_cube(tmp_path / "base.cube")
    cube_3d = _write_3d_cube(tmp_path / "final.cube")
    # 10 points (the C++ accepts 10/20/32 only), SDR identity on DesktopLUT's (i/9)^2 grid
    gs = {"point_count": 10, "points": [(i / 9) ** 2 for i in range(10)],
          "deviations": {ch: [1.0] * 10 for ch in ("r", "g", "b")}}
    mm = {"monitor": 0, "mode": "SDR"}

    calls: list[tuple[str, dict]] = [
        ("state.get", {}),
        ("windows.query_monitors", {}),
        ("windows.query_profiles", {"monitor": 0}),
        ("windows.query_gamma_ramp", {"monitor": 0}),
        ("windows.set_hdr", {"monitor": 0, "enable": True}),
        ("windows.set_hdr", {"monitor": 0, "enable": False}),
        ("corrections.disable_all", {}),
        ("layers.set", {**mm, "white_balance": False, "grayscale": False}),
        ("calibration.enter", {**mm, "dummy_icc_path": "C:/dlc/sRGB.icm", "reason": "contract test"}),
        ("calibration.status", {}),
        ("mhc.set_primaries", {**mm, "primaries": {"rx": 0.64, "ry": 0.33, "gx": 0.30,
                                                   "gy": 0.60, "bx": 0.15, "by": 0.06}}),
        ("mhc.set_white", {**mm, "x": 0.3127, "y": 0.3290}),
        ("mhc.set_base_grayscale", {**mm, **gs}),
        ("mhc.set_base_lut", {**mm, "cube_path": str(cube_1d), "peak_nits": 600.0}),
        ("mhc.set_correction_grayscale", {**mm, **gs}),
        ("mhc.apply", mm),
        ("maintenance.verify_mhc", mm),
        ("mhc.grayscale_live_begin", mm),
        ("mhc.grayscale_set_live", {**mm, "grayscale": gs}),
        ("mhc.grayscale_commit", mm),
        ("mhc.grayscale_cancel", mm),           # post-commit cancel: tolerated no-op, canceled:false
        ("runtime.set_3dlut", {**mm, "cube_path": str(cube_3d)}),
        ("hook.set_routing", {"action": "confirm"}),   # the DWM-hook twin-routing verb (2026-09-03)
        ("runtime.clear_3dlut", mm),
        ("runtime.set_grayscale_tweak", {**mm, "grayscale_tweak": gs}),
        ("runtime.disable_grayscale_tweak", mm),
        ("runtime.set_fald_params", {"monitor": 0, "mode": "HDR", "params_path": str(_write_fald_panel(tmp_path / "hdr.bin", "pq"))}),
        ("runtime.fald_debug", {"monitor": 0, "mode": "HDR", "debug_mode": 1}),
        ("runtime.fald_dump", {"monitor": 0, "mode": "SDR", "dir": str(tmp_path)}),   # the live mode (set_hdr off above)
        ("runtime.set_fald_params", {"monitor": 0, "mode": "SDR", "params_path": str(_write_fald_panel(tmp_path / "sdr.bin", "gamma"))}),
        ("runtime.fald_debug", {"monitor": 0, "mode": "SDR", "debug_mode": 4}),
        ("runtime.fald_temporal", {"monitor": 0, "mode": "SDR", "temporal_mode": 3, "closure": 0.72}),
        ("runtime.fald_starfield", {"monitor": 0, "mode": "SDR", "enabled": True, "even": 0.8, "even_reach": 6}),
        ("layers.set", {**mm, "fald": True}),
        ("layers.set", {**mm, "fald": False}),
        ("mhc.remove", mm),
        ("calibration.exit", {"restore_snapshot": False}),
    ]

    spec = _spec_methods()
    exercised = set()
    for method, params in calls:
        response = client.call(method, params)
        assert response.ok, (method, response.error)
        assert method in spec, f"mock/sequence drives {method!r} but the spec does not advertise it"
        missing = set(spec[method]["result"]) - set((response.result or {}).keys())
        assert not missing, f"{method}: mock response missing spec result keys {sorted(missing)}"
        exercised.add(method)

    unexercised = set(spec) - exercised
    assert not unexercised, f"spec methods never exercised against the mock: {sorted(unexercised)}"


def test_controller_only_speaks_advertised_methods():
    """Static: every wire method CalibrationController drives must be in the spec
    (guards controller drift — a new controller call needs a contract entry first)."""
    source = (Path(__file__).resolve().parents[1] / "src" / "dlc" / "controller.py").read_text(encoding="utf-8")
    driven = set(re.findall(r'self\.call\(\s*\n?\s*"([\w.]+)"', source))
    advertised = set(_spec_methods())
    unadvertised = driven - advertised
    assert not unadvertised, f"controller drives methods the spec does not advertise: {sorted(unadvertised)}"


# --------------------------------------------------------------------------
# 2. spec ⇄ C++ (static conformance; skips when the C++ tree is absent)
# --------------------------------------------------------------------------
# A wire-method dispatch comparison in the C++: a BARE `m == "x"` / `method == "x"` (the
# Dispatch tables). The negative look-behind excludes member accesses such as the hook-routing
# code's `e.method == "order"` (a routing-entry FIELD, not a wire method) — without it the
# reverse pin reported `order`/`pinned` as unadvertised server methods (2026-09-04).
_CPP_DISPATCH_RE = r'(?<![.\w])(?:m|method)\s*==\s*"([^"]+)"'


def _cpp_text() -> str:
    if not CPP_SERVER.exists():
        pytest.skip(f"C++ IPC server not found at {CPP_SERVER}")
    return CPP_SERVER.read_text(encoding="utf-8", errors="replace")


def test_every_cpp_handled_method_is_advertised():
    """Reverse of Phase 7a's existence pin: a method the C++ serves but the spec
    doesn't advertise is silent contract drift (this is how windows.set_hdr and the
    grayscale live-edit quartet went missing from the spec — fable Phase 9)."""
    text = _cpp_text()
    handled = set(re.findall(_CPP_DISPATCH_RE, text))
    advertised = set(_spec_methods())
    unadvertised = sorted(handled - advertised)
    assert not unadvertised, f"C++ serves methods the spec does not advertise: {unadvertised}"


def _cpp_handler_bodies() -> dict[str, str]:
    """Map wire method -> its C++ handler function body (best-effort static parse)."""
    text = _cpp_text()
    # Dispatch tables: `if (method == "x") { HandleX(...)` and `if (m == "x") DoX(...)`.
    method_to_fn: dict[str, str] = {}
    for method, fn in re.findall(_CPP_DISPATCH_RE + r'\s*\)\s*\{?\s*(\w+)\(', text):
        method_to_fn.setdefault(method, fn)
    bodies: dict[str, str] = {}
    for method, fn in method_to_fn.items():
        m = re.search(rf'\n(?:void|LRESULT|bool)\s+{fn}\([^)]*\)\s*\{{(.*?)\n\}}', text, re.DOTALL)
        if m:
            bodies[method] = m.group(1)
    return bodies


def test_cpp_handler_result_keys_cover_spec_shapes():
    """Shape conformance: each handler's `result.set("key", ...)` calls must cover the
    spec's declared result keys (minus explicitly ticketed gaps). Static — the deepest
    contract check available without running the Windows build."""
    bodies = _cpp_handler_bodies()
    spec = _spec_methods()
    problems: list[str] = []
    for method, entry in spec.items():
        body = bodies.get(method)
        if body is None:
            problems.append(f"{method}: no handler body found for static shape check")
            continue
        set_keys = set(re.findall(r'result\.set\("([^"]+)"', body))
        ticketed = CPP_TICKETED_RESULT_KEYS.get(method, set())
        missing = set(entry["result"]) - set_keys - ticketed
        if missing:
            problems.append(f"{method}: C++ handler never sets spec result keys {sorted(missing)}")
    assert not problems, "\n".join(problems)


def test_spec_gui_thread_flags_match_cpp_dispatch():
    """gui_thread_required must mirror the C++ Dispatch routing: methods served on the
    pipe thread (before the IsMutatingMethod marshal) are NOT gui-thread methods.
    Pins the fable Phase 9 fix (maintenance.verify_mhc wrongly claimed the GUI thread)."""
    text = _cpp_text()
    dispatch = text[text.find("std::string Dispatch("):text.find("// Pipe server")]
    # Methods dispatched by name BEFORE the IsMutatingMethod(...) marshal run off-thread.
    off_thread = set(re.findall(r'method\s*==\s*"([^"]+)"', dispatch[:dispatch.find("IsMutatingMethod")]))
    for method, entry in _spec_methods().items():
        expected = method not in off_thread
        assert entry["gui_thread_required"] is expected, (
            f"{method}: spec says gui_thread_required={entry['gui_thread_required']} "
            f"but the C++ Dispatch routes it {'off' if not expected else 'onto'} the GUI thread")


def test_no_gui_thread_branch_for_a_method_dispatch_already_serves():
    """`Dispatch` answers some methods on the PIPE thread before the IsMutatingMethod marshal,
    so a branch for one of those in HandleCalibrationGuiCommand can never run. One such branch
    existed for maintenance.verify_mhc and misled about the threading (fable Phase 9, T4); this
    catches the next one, whichever method it is."""
    text = _cpp_text()
    dispatch = text[text.find("std::string Dispatch("):text.find("// Pipe server")]
    off_thread = set(re.findall(r'method\s*==\s*"([^"]+)"',
                                dispatch[:dispatch.find("IsMutatingMethod")]))
    gui_start = text.find("LRESULT HandleCalibrationGuiCommand(")
    assert gui_start != -1, "HandleCalibrationGuiCommand not found in the C++ IPC server"
    gui_table = text[gui_start:text.find("\nLRESULT ", gui_start + 1)]
    gui_methods = set(re.findall(r'm\s*==\s*"([^"]+)"', gui_table))
    dead = sorted(off_thread & gui_methods)
    assert not dead, (f"HandleCalibrationGuiCommand has unreachable branches for {dead} — "
                      "Dispatch already serves them on the pipe thread")


# --------------------------------------------------------------------------
# 3. Behavioural fidelity pins (semantics sim correctness depends on)
# --------------------------------------------------------------------------
def test_verify_mhc_requires_an_applied_profile():
    """C++ DoVerifyMhc: verified = enabled && profile baked. Staged-but-unapplied params
    must NOT verify — previously the mock passed any non-empty staged dict, letting a sim
    run pass a verify gate hardware would fail."""
    ctrl = CalibrationController.mock()
    ctrl.enter_neutral(0, "SDR", "C:/dlc/sRGB.icm")
    ctrl.set_primaries(0, "SDR", {"rx": 0.64, "ry": 0.33, "gx": 0.30, "gy": 0.60, "bx": 0.15, "by": 0.06})
    assert ctrl.verify_mhc(0, "SDR")["verified"] is False  # staged only — no apply yet
    applied = ctrl.apply_mhc(0, "SDR")
    assert applied["mhc"]["applied"] is True
    assert applied["mhc"]["profile_name"]  # C++ reports the baked profile inside the mhc object
    assert ctrl.verify_mhc(0, "SDR")["verified"] is True
    ctrl.remove_mhc(0, "SDR")
    assert ctrl.verify_mhc(0, "SDR")["verified"] is False


def test_cube_path_validation_matches_cpp(tmp_path):
    """C++ validates cube paths up-front (existence for set_3dlut; existence + 1D parse
    for set_base_lut) so a phantom path fails with a clear error — the mock must too,
    or the Phase-5 cwd-as-cube bug class survives --simulate and dies on hardware."""
    ctrl = CalibrationController.mock()
    with pytest.raises(DesktopLutApiError, match="cube_path does not exist"):
        ctrl.set_3dlut(0, "SDR", str(tmp_path / "phantom.cube"))
    with pytest.raises(DesktopLutApiError, match="cube_path does not exist"):
        ctrl.set_base_lut(0, "SDR", str(tmp_path / "phantom.cube"))
    not_1d = _write_3d_cube(tmp_path / "3d.cube")
    with pytest.raises(DesktopLutApiError, match="not a valid 1D"):
        ctrl.set_base_lut(0, "SDR", str(not_1d))
    ok_1d = _write_1d_cube(tmp_path / "1d.cube")
    assert ctrl.set_base_lut(0, "SDR", str(ok_1d))["mhc"]["base_lut"]["cube_path"] == str(ok_1d)


def test_fald_layer_is_per_mode_with_transfer_check(tmp_path):
    """2026-09-14 (work guide P7/C8): the FALD layer runs in HDR and in SDR under ACM. The mock mirrors the
    C++: set_fald_params accepts both modes but refuses a panel file whose transfer does not match (an HDR
    PQ fit on the SDR row or the reverse), layers.set toggles fald per mode, state.get reports it per pair,
    and query_monitors tells ACM_SDR from SDR (which the DXGI colour space could not)."""
    server = MockDesktopLutServer()
    client = DesktopLutClient(transport=MockDesktopLutTransport(server))
    pq = _write_fald_panel(tmp_path / "hdr_pq.bin", "pq")
    gamma = _write_fald_panel(tmp_path / "sdr_gamma.bin", "gamma")
    ok = client.call("runtime.set_fald_params", {"monitor": 0, "mode": "SDR", "params_path": str(gamma)})
    assert ok.ok and ok.result["transfer"] == "gamma" and ok.result["monitor_mode"] == "0:SDR"
    ok = client.call("runtime.set_fald_params", {"monitor": 0, "mode": "HDR", "params_path": str(pq)})
    assert ok.ok and ok.result["transfer"] == "pq"
    bad = client.send(DesktopLutCommand("runtime.set_fald_params", {"monitor": 0, "mode": "SDR", "params_path": str(pq)}),
                      raise_on_error=False)
    assert bad.ok is False and bad.error == "panel file transfer pq (HDR fit) does not match mode SDR"   # C++ text
    bad = client.send(DesktopLutCommand("runtime.set_fald_params", {"monitor": 0, "mode": "HDR", "params_path": str(gamma)}),
                      raise_on_error=False)
    assert bad.ok is False and bad.error == "panel file transfer gamma (SDR fit) does not match mode HDR"
    # per-mode toggle + state
    r = client.call("layers.set", {"monitor": 0, "mode": "SDR", "fald": True})
    assert r.ok and r.result["after"]["fald"] is True and r.result["regenerated"] is False
    assert r.result["after"]["fald_params_path"] == str(gamma)          # C++ LayersJson carries the path
    st = client.call("state.get", {}).result
    assert st["layers"]["0:SDR"]["fald"] is True and st["layers"]["0:HDR"]["fald"] is False
    # the C++ reports the fald settings inside layers[key] for every pair — never under runtime
    assert st["layers"]["0:SDR"]["fald_params_path"] == str(gamma) and st["layers"]["0:SDR"]["fald_file_transfer"] == "gamma"
    assert st["layers"]["0:HDR"]["fald_params_path"] == str(pq) and st["layers"]["0:HDR"]["fald_file_transfer"] == "pq"
    assert "fald_file_transfer" not in st["layers"]["1:SDR"] and st["layers"]["1:SDR"]["fald_params_path"] == ""
    assert "0:SDR" not in st["runtime"]
    # black-frame LED boost (C12): an FLD4 file is classified by its transfer word like FLD3, and state.get says
    # whether the configured file carries a boost LUT (every pair; false without a file / for FLD1-3 / step count 0)
    assert st["layers"]["0:HDR"]["fald_boost_in_file"] is False and st["layers"]["0:SDR"]["fald_boost_in_file"] is False
    assert st["layers"]["1:SDR"]["fald_boost_in_file"] is False
    pq4 = _write_fald_panel(tmp_path / "hdr_pq_boost.bin", "pq", boost_steps=15)
    ok = client.call("runtime.set_fald_params", {"monitor": 0, "mode": "HDR", "params_path": str(pq4)})
    assert ok.ok and ok.result["transfer"] == "pq"
    bad = client.send(DesktopLutCommand("runtime.set_fald_params", {"monitor": 0, "mode": "SDR", "params_path": str(pq4)}),
                      raise_on_error=False)
    assert bad.ok is False and bad.error == "panel file transfer pq (HDR fit) does not match mode SDR"
    st4 = client.call("state.get", {}).result
    assert st4["layers"]["0:HDR"]["fald_boost_in_file"] is True and st4["layers"]["0:HDR"]["fald_file_transfer"] == "pq"
    assert st4["layers"]["0:SDR"]["fald_boost_in_file"] is False
    empty4 = _write_fald_panel(tmp_path / "hdr_pq_boost0.bin", "pq", boost_steps=25)      # out of range: not a boost file
    client.call("runtime.set_fald_params", {"monitor": 0, "mode": "HDR", "params_path": str(empty4)})
    assert client.call("state.get", {}).result["layers"]["0:HDR"]["fald_boost_in_file"] is False
    client.call("runtime.set_fald_params", {"monitor": 0, "mode": "HDR", "params_path": str(pq)})
    # LED lag: 0 off / 3 the panel clock, persisted per mode, reported in layers[key], refusals word for word; the first-
    # order modes 1 / 2 (tau_rise_ms / tau_fall_ms / delay_frames) and the plain-mean parity -2 were removed 2026-11-12
    tmp = client.call("runtime.fald_temporal", {"monitor": 0, "mode": "SDR", "temporal_mode": 3})
    assert tmp.ok and tmp.result["temporal_mode"] == 3 and set(tmp.result) == {"monitor_mode", "temporal_mode", "closure", "parity",
                                                                                "settle_frames_60hz"}
    st = client.call("state.get", {}).result
    assert st["layers"]["0:SDR"]["fald_temporal_mode"] == 3 and st["layers"]["0:HDR"]["fald_temporal_mode"] == 0   # per mode
    for gone in ("fald_tau_rise_ms", "fald_tau_fall_ms", "fald_delay_frames"):
        assert gone not in st["layers"]["0:SDR"], gone
    for mode in (1, 2, 4):
        bad = client.send(DesktopLutCommand("runtime.fald_temporal", {"monitor": 0, "mode": "SDR", "temporal_mode": mode}), raise_on_error=False)
        assert not bad.ok and bad.error == "temporal_mode must be 0 (off) or 3 (panel clock)"
    for gone in ("tau_rise_ms", "tau_fall_ms", "delay_frames"):
        bad = client.send(DesktopLutCommand("runtime.fald_temporal", {"monitor": 0, "mode": "SDR", gone: 0}), raise_on_error=False)
        assert not bad.ok and bad.error == f"{gone} was removed with temporal modes 1 / 2 (only 0 off and 3 panel clock remain)"
    bad = client.send(DesktopLutCommand("runtime.fald_temporal", {"monitor": 0, "mode": "SDR"}), raise_on_error=False)
    assert not bad.ok and bad.error.startswith("missing parameter: temporal_mode")
    off = client.call("runtime.fald_temporal", {"monitor": 0, "mode": "SDR", "temporal_mode": 0})
    assert off.ok and off.result["settle_frames_60hz"] == 0
    # temporal mode 3 "panel clock" (2026-09-20, work guide C13): closure + parity, defaults 0.72 / -1 (unknown), per mode
    st3 = client.call("state.get", {}).result["layers"]
    assert st3["0:HDR"]["fald_temporal_closure"] == 0.72 and st3["0:HDR"]["fald_temporal_parity"] == -1
    pc = client.call("runtime.fald_temporal", {"monitor": 0, "mode": "HDR", "temporal_mode": 3, "closure": 0.72, "parity": -1})
    assert pc.ok and pc.result["temporal_mode"] == 3 and pc.result["closure"] == 0.72 and pc.result["parity"] == -1
    assert pc.result["settle_frames_60hz"] == 14                                        # mode 3: 2 ceil(ln 0.0005 / ln 0.28) + 2 refreshes
    only_parity = client.call("runtime.fald_temporal", {"monitor": 0, "mode": "HDR", "parity": 1})
    assert only_parity.ok and only_parity.result["temporal_mode"] == 3 and only_parity.result["parity"] == 1
    only_closure = client.call("runtime.fald_temporal", {"monitor": 0, "mode": "HDR", "closure": 0.5})
    assert only_closure.ok and only_closure.result["closure"] == 0.5 and only_closure.result["settle_frames_60hz"] == 24
    st3 = client.call("state.get", {}).result["layers"]
    assert st3["0:HDR"]["fald_temporal_mode"] == 3 and st3["0:HDR"]["fald_temporal_closure"] == 0.5 and st3["0:HDR"]["fald_temporal_parity"] == 1
    assert st3["0:SDR"]["fald_temporal_mode"] == 0 and st3["0:SDR"]["fald_temporal_closure"] == 0.72                # per mode
    bad = client.send(DesktopLutCommand("runtime.fald_temporal", {"monitor": 0, "mode": "HDR", "closure": 0.01}), raise_on_error=False)
    assert not bad.ok and bad.error == "closure must be 0.05..1"
    bad = client.send(DesktopLutCommand("runtime.fald_temporal", {"monitor": 0, "mode": "HDR", "parity": 2}), raise_on_error=False)
    assert not bad.ok and bad.error == "parity must be -1 (unknown), 0 or 1"
    bad = client.send(DesktopLutCommand("runtime.fald_temporal", {"monitor": 0, "mode": "HDR", "parity": -2}), raise_on_error=False)
    assert not bad.ok and bad.error == "parity must be -1 (unknown), 0 or 1"                 # the removed plain-mean arm
    assert client.call("state.get", {}).result["layers"]["0:HDR"]["fald_temporal_closure"] == 0.5                   # a refusal stores nothing
    client.call("runtime.fald_temporal", {"monitor": 0, "mode": "HDR", "temporal_mode": 0, "closure": 0.72, "parity": -1})
    # ... and the C++ handler carries the same refusals word for word
    if CPP_SERVER.exists():
        cpp = CPP_SERVER.read_text(encoding="utf-8", errors="replace")
        for text in ("temporal_mode must be 0 (off) or 3 (panel clock)", "closure must be 0.05..1",
                     "parity must be -1 (unknown), 0 or 1",
                     "missing parameter: temporal_mode (0|3), closure (0.05..1) or parity (-1|0|1)",
                     " was removed with temporal modes 1 / 2 (only 0 off and 3 panel clock remain)"):
            assert text in cpp, text
    # starfield balancing (2026-09-19, work guide S1): partial updates, persisted per mode, reported in layers[key]
    st0 = client.call("state.get", {}).result["layers"]["0:SDR"]
    assert st0["fald_starfield"] is False and st0["fald_star_even"] == 0.8 and "fald_star_lift" not in st0
    assert st0["fald_star_target_sigma"] == 0.0 and st0["fald_star_keep_nits"] == 100.0  # geometric mean + absolute floor (round 7)
    assert st0["fald_star_even_reach"] == 8 and st0["fald_star_reach"] == 2 and st0["fald_star_strength"] == 1.0
    assert (st0["fald_star_area_lo"], st0["fald_star_area_hi"], st0["fald_star_nb_lo"], st0["fald_star_nb_hi"]) == (40.0, 160.0, 0.15, 0.30)
    assert st0["fald_star_target_gain"] == 1.0 and st0["fald_star_cap_nits"] == 0.0 and st0["fald_star_peak_hi"] == 0.0
    sf = client.call("runtime.fald_starfield", {"monitor": 0, "mode": "SDR", "enabled": True, "even": 0.7, "even_reach": 6})
    assert sf.ok and sf.result["enabled"] is True and sf.result["even"] == 0.7 and sf.result["even_reach"] == 6
    assert "lift" not in sf.result and sf.result["reach"] == 2 and sf.result["area_hi"] == 160.0      # untouched fields = defaults
    one = client.call("runtime.fald_starfield", {"monitor": 0, "mode": "SDR", "strength": 0.5})         # a partial update
    assert one.ok and one.result["enabled"] is True and one.result["even"] == 0.7 and one.result["strength"] == 0.5
    sig = client.call("runtime.fald_starfield", {"monitor": 0, "mode": "SDR", "target_sigma": 1.5, "keep_nits": 60})
    assert sig.ok and sig.result["target_sigma"] == 1.5 and sig.result["keep_nits"] == 60.0 and sig.result["even"] == 0.7
    assert client.call("state.get", {}).result["layers"]["0:SDR"]["fald_star_keep_nits"] == 60.0
    assert client.call("state.get", {}).result["layers"]["0:SDR"]["fald_star_target_sigma"] == 1.5
    assert client.call("state.get", {}).result["layers"]["0:HDR"]["fald_star_target_sigma"] == 0.0   # per mode
    st = client.call("state.get", {}).result
    assert st["layers"]["0:SDR"]["fald_starfield"] is True and st["layers"]["0:SDR"]["fald_star_even_reach"] == 6
    assert st["layers"]["0:SDR"]["fald_star_strength"] == 0.5
    assert st["layers"]["0:HDR"]["fald_starfield"] is False and st["layers"]["0:HDR"]["fald_star_even_reach"] == 8   # per mode
    for bad_params, text in (({"even": 1.5}, "even must be 0..1"), ({"lift": 0}, "lift was retired: the starfield only pulls peaks down"),
                             ({"target_gain": 0.01}, "target_gain must be 0.05..2"),
                             ({"target_sigma": 4.5}, "target_sigma must be 0..4"), ({"target_sigma": -1}, "target_sigma must be 0..4"),
                             ({"keep_nits": 20000}, "keep_nits must be 0..10000 (0 = no floor)"),
                             ({"even_reach": 13}, "even_reach must be an integer 0..12"),
                             ({"even_reach": 2.5}, "even_reach must be an integer 0..12"),
                             ({"cap_nits": 20000}, "cap_nits must be 0..10000 (0 = none)"),
                             ({"strength": 2}, "strength must be 0..1"), ({"reach": 5}, "reach must be an integer 0..4"),
                             ({"peak_hi": -1}, "peak_hi must be 0..10000 (0 = no limit)"),
                             ({"nb_lo": 1.5}, "nb_lo must be 0..1"), ({"nb_hi": -0.2}, "nb_hi must be 0..1"),
                             ({"area_lo": -1}, "area_lo must be 0..1000000 px^2"),
                             ({"area_hi": 10}, "area_hi must be >= area_lo"),              # the stored area_lo is 40
                             ({"nb_lo": 0.5}, "nb_hi must be >= nb_lo"),                   # the stored nb_hi is 0.30
                             ({"enabled": 1}, "enabled must be a boolean")):
        bad = client.send(DesktopLutCommand("runtime.fald_starfield", {"monitor": 0, "mode": "SDR", **bad_params}), raise_on_error=False)
        assert not bad.ok and bad.error == text, (bad_params, bad.error)
    bad = client.send(DesktopLutCommand("runtime.fald_starfield", {"monitor": 0, "mode": "SDR"}), raise_on_error=False)
    missing = ("missing parameter: enabled, even, target_gain, target_sigma, keep_nits, even_reach, cap_nits, strength, area_lo, "
               "area_hi, peak_hi, reach, nb_lo, nb_hi or auto")
    assert not bad.ok and bad.error == missing
    # a refused call stores NOTHING (the valid `even` next to the bad `reach` is dropped too)
    bad = client.send(DesktopLutCommand("runtime.fald_starfield", {"monitor": 0, "mode": "SDR", "even": 0.1, "reach": 9}), raise_on_error=False)
    assert not bad.ok and client.call("state.get", {}).result["layers"]["0:SDR"]["fald_star_even"] == 0.7
    pair = client.call("runtime.fald_starfield", {"monitor": 0, "mode": "SDR", "area_lo": 200, "area_hi": 300, "enabled": False})
    assert pair.ok and pair.result["area_lo"] == 200.0 and pair.result["area_hi"] == 300.0 and pair.result["enabled"] is False
    # the flank fade (its switch, item L, its governor) and the core's A/B switch were removed 2026-11-12: no verb, no
    # state field; the core reports KC5, the rule that ships
    st0 = client.call("state.get", {}).result["layers"]
    for gone in ("fald_flank_fade", "fald_low_ext", "fald_flank_fade_governor"):
        assert gone not in st0["0:SDR"] and gone not in st0["0:HDR"], gone
    assert st0["0:SDR"]["fald_core_mode"] == 4 and st0["0:SDR"]["fald_core_mode_name"] == "KC5"
    for verb in ("runtime.fald_flank_fade", "runtime.fald_core_mode"):
        assert verb not in _spec_methods(), verb
        bad = client.send(DesktopLutCommand(verb, {"monitor": 0, "mode": "SDR", "enabled": True, "core": 4}), raise_on_error=False)
        assert not bad.ok, verb
    if CPP_SERVER.exists():
        cpp = CPP_SERVER.read_text(encoding="utf-8", errors="replace")
        for gone in ("runtime.fald_flank_fade", "runtime.fald_core_mode", "fald_flank_fade", "fald_low_ext", "fald_tau_rise_ms",
                     "fald_delay_frames"):
            assert f'"{gone}"' not in cpp, gone
        assert 'l.set("fald_core_mode_name", JStr(FaldCoreModeName(fs.coreMode)));' in cpp
    dbg9 = client.call("runtime.fald_debug", {"monitor": 0, "mode": "SDR", "debug_mode": 12})
    assert dbg9.ok and dbg9.result["debug_mode"] == 9                                    # clamped to the last view
    dbg = client.call("runtime.fald_debug", {"monitor": 0, "mode": "SDR", "debug_mode": 4})
    assert dbg.ok and dbg.result["debug_mode"] == 4
    assert client.call("state.get", {}).result["layers"]["0:SDR"]["fald_debug_mode"] == 4
    # fald_dump is of the live mode (the monitor is in SDR here)
    bad = client.send(DesktopLutCommand("runtime.fald_dump", {"monitor": 0, "mode": "HDR", "dir": str(tmp_path)}),
                      raise_on_error=False)
    assert bad.ok is False and bad.error == "monitor is in SDR, not HDR"
    assert client.call("runtime.fald_dump", {"monitor": 0, "mode": "SDR", "dir": str(tmp_path)}).ok
    # calibration.enter clears the flag of the calibrated pair but keeps the panel file (C++ DoEnterNeutral)
    client.call("calibration.enter", {"monitor": 0, "mode": "SDR", "dummy_icc_path": "C:/dlc/sRGB.icm"})
    st = client.call("state.get", {}).result
    assert st["layers"]["0:SDR"]["fald"] is False and st["layers"]["0:SDR"]["fald_params_path"] == str(gamma)
    client.call("calibration.exit", {"restore_snapshot": True})
    st = client.call("state.get", {}).result
    assert st["layers"]["0:SDR"]["fald"] is True and set(server.state.layers["0:SDR"]) <= set(server.LAYER_NAMES)
    # desktop_gamma / tonemap stay HDR-only in SDR
    bad = client.send(DesktopLutCommand("layers.set", {"monitor": 0, "mode": "SDR", "tonemap": True}), raise_on_error=False)
    assert bad.ok is False and "HDR-only" in (bad.error or "")
    # disable_all clears the shader flags in both modes
    assert client.call("corrections.disable_all", {}).ok
    assert client.call("state.get", {}).result["layers"]["0:SDR"]["fald"] is False
    # ACM detection (C8): the pipe now distinguishes ACM_SDR from a plain SDR desktop
    mons = client.call("windows.query_monitors", {}).result["monitors"]
    assert mons[0]["color_space"] == "SDR" and "color_mode_source" in mons[0]
    server.state.acm[0] = True
    mons = client.call("windows.query_monitors", {}).result["monitors"]
    assert mons[0]["color_space"] == "ACM_SDR" and mons[0]["hdr_active"] is False
    client.call("windows.set_hdr", {"monitor": 0, "enable": True})
    assert client.call("windows.query_monitors", {}).result["monitors"][0]["color_space"] == "HDR"


_FALD_REFUSAL_CODES = ("none", "no_file", "bad_file", "lattice_mismatch", "twin_routing_unconfirmed",
                       "build_failed", "legacy_sdr")


_STAR_V1 = {"keep_nits": 100.0, "even_reach": 8, "area_lo": 40.0, "area_hi": 160.0, "reach": 2}
_STAR_AUTO_GOVERNED = "auto cannot be combined with keep_nits, even_reach, area_lo, area_hi or reach"


def _star_panel(path: Path) -> dict:
    """A real panel file of a 16 x 9-zone panel; returns the governed numbers AUTO gives it (nothing like the v1 ones)."""
    from dlc.fald.export import export_panel_params
    from dlc.fald.model import FaldModel, FaldParams
    from dlc.fald.starfield import resolve_auto_for_panel
    from dlc.fald.panelfile import read_panel_file
    m = FaldModel(FaldParams(cols=16, rows=9, stat_area0_px2=18000.0, tmin=2.5e-4, white_nits=1000.0))
    export_panel_params(m, path)
    r = resolve_auto_for_panel(read_panel_file(path))
    assert (r.area_lo, r.area_hi, r.even_reach) == (160.0, 640.0, 2) and r.keep_nits > 800.0
    return {"keep_nits": r.keep_nits, "even_reach": r.even_reach, "area_lo": r.area_lo, "area_hi": r.area_hi, "reach": r.reach}


def test_starfield_auto_over_the_pipe(tmp_path):
    """STAR TUNING (runtime.fald_starfield `auto`): AUTO resolves the five panel-dependent settings from the panel file and
    never overwrites the stored ones; any of the five without `auto` = CUSTOM, as clients older than AUTO expect."""
    pytest.importorskip("scipy")
    client = DesktopLutClient(transport=MockDesktopLutTransport(MockDesktopLutServer()))
    pair = {"monitor": 0, "mode": "HDR"}
    layer = lambda: client.call("state.get", {}).result["layers"]["0:HDR"]
    stored = lambda: {k: layer()["fald_star_" + k] for k in _STAR_V1}
    star = lambda **kw: client.call("runtime.fald_starfield", {**pair, **kw})
    refused = lambda **kw: client.send(DesktopLutCommand("runtime.fald_starfield", {**pair, **kw}), raise_on_error=False)

    # a fresh install: AUTO without a panel file = the v1 numbers, and says so
    assert layer()["fald_star_auto"] is True and stored() == _STAR_V1
    assert layer()["fald_star_effective"] == {"source": "fallback", **_STAR_V1, "span": 12}
    # a file AUTO cannot use is the same (a header without its tables)
    stub = _write_fald_panel(tmp_path / "stub.bin", "pq")
    client.call("runtime.set_fald_params", {**pair, "params_path": str(stub)})
    assert layer()["fald_star_effective"]["source"] == "fallback"
    # with the panel's file: its own numbers in effect, the stored ones untouched
    auto = _star_panel(tmp_path / "panel.bin")
    client.call("runtime.set_fald_params", {**pair, "params_path": str(tmp_path / "panel.bin")})
    assert layer()["fald_star_effective"] == {"source": "auto", **auto, "span": 25} and stored() == _STAR_V1
    eff = layer()["fald_star_effective"]
    assert all(isinstance(eff[k], float) for k in ("keep_nits", "area_lo", "area_hi"))
    assert all(isinstance(eff[k], int) for k in ("even_reach", "reach", "span"))

    # the other settings leave AUTO alone, with and without `auto`
    r = star(enabled=True, even=0.7, strength=0.5, target_gain=1.1, target_sigma=0.5, cap_nits=900, peak_hi=2000, nb_lo=0.1, nb_hi=0.4)
    assert r.ok and r.result["auto"] is True and r.result["even"] == 0.7
    r = star(auto=True, even=0.6)
    assert r.result["auto"] is True and r.result["even"] == 0.6 and layer()["fald_star_effective"]["source"] == "auto"

    # AUTO with a governed key: refused, nothing of the call stored
    for key, v in _STAR_V1.items():
        bad = refused(auto=True, even=0.1, **{key: v})
        assert not bad.ok and bad.error == _STAR_AUTO_GOVERNED, key
    assert layer()["fald_star_even"] == 0.6 and layer()["fald_star_auto"] is True
    assert refused(auto=1).error == "auto must be a boolean" and refused(auto=None).error == "auto must be a boolean"
    # (the order of the checks: the switches, the retired lift, the numbers, then the combination)
    assert refused(auto="x", lift=1).error == "auto must be a boolean"
    assert refused(auto=True, reach=9).error == "reach must be an integer 0..4"
    assert refused(even="0.5").error == "even must be 0..1" and refused(keep_nits=True).error == "keep_nits must be 0..10000 (0 = no floor)"
    assert star(auto=True, keep_nits=None).result["auto"] is True                        # null = not given

    # `auto` false alone: CUSTOM starts from AUTO's numbers while the stored five are the v1 defaults
    r = star(auto=False)
    assert r.result["auto"] is False and {k: r.result[k] for k in _STAR_V1} == auto == stored()
    assert layer()["fald_star_effective"] == {"source": "custom", **auto, "span": 25}
    # back to AUTO: the stored (no longer default) numbers stay, and a later `auto` false keeps them
    assert star(reach=3, area_hi=700).result["auto"] is False
    mine = {**auto, "reach": 3, "area_hi": 700.0}
    assert star(auto=True).result["auto"] is True and stored() == mine
    assert layer()["fald_star_effective"] == {"source": "auto", **auto, "span": 25}
    star(auto=False)
    assert stored() == mine and layer()["fald_star_effective"] == {"source": "custom", **mine, "span": 26}

    # a client older than AUTO: one governed key and the pair is CUSTOM with ITS number, the other four as stored
    for key, v, span in (("keep_nits", 60.0, 12), ("even_reach", 5, 12), ("area_lo", 20.0, 12), ("area_hi", 900.0, 30), ("reach", 1, 12)):
        c2 = DesktopLutClient(transport=MockDesktopLutTransport(MockDesktopLutServer()))
        c2.call("runtime.set_fald_params", {**pair, "params_path": str(tmp_path / "panel.bin")})
        for extra in ({}, {"auto": False}):                                              # `auto` false says the same
            r = c2.call("runtime.fald_starfield", {**pair, key: v, **extra})
            assert r.result["auto"] is False and {k: r.result[k] for k in _STAR_V1} == {**_STAR_V1, key: v}
        e = c2.call("state.get", {}).result["layers"]
        assert e["0:HDR"]["fald_star_effective"] == {"source": "custom", **_STAR_V1, key: v, "span": span}
        assert e["0:SDR"]["fald_star_auto"] is True                                      # per mode


def test_cpp_starfield_auto_matches_the_mock():
    """The C++ side of the same contract, word for word: refusals, reply key, state keys."""
    text = _cpp_text()
    body = _cpp_handler_bodies()["runtime.fald_starfield"]
    spec = _spec_methods()["runtime.fald_starfield"]
    for refusal in ("enabled must be a boolean", "auto must be a boolean", _STAR_AUTO_GOVERNED,
                    "missing parameter: enabled, even, target_gain, target_sigma, keep_nits, even_reach, cap_nits, strength, area_lo, "
                    "area_hi, peak_hi, reach, nb_lo, nb_hi or auto"):
        assert f'error = "{refusal}"' in body, refusal
    # the governed rows of the C++ key table are the mock's five
    rows = dict(re.findall(r'\{ "(\w+)", [^}]*?(true|false) \},', body))
    from dlc.desktoplut_mock import _FALD_STAR_GOVERNED, _FALD_STAR_KEYS
    assert list(rows) == list(_FALD_STAR_KEYS)
    assert {k for k, v in rows.items() if v == "true"} == set(_FALD_STAR_GOVERNED) == set(_STAR_V1)
    assert set(rows) | {"enabled", "auto", "monitor", "mode"} == set(spec["params"])
    assert 'result.set("auto"' in body and spec["result"]["auto"] == "boolean"
    for key in ("fald_star_auto", "fald_star_effective"):
        assert f'"{key}"' in text, key
    block = text[text.index("act::FaldStarEffectiveOf("):text.index('"fald_star_effective", e')]
    assert re.findall(r'e\.set\("(\w+)"', block) == ["source", "keep_nits", "even_reach", "area_lo", "area_hi", "reach", "span"]


def test_fald_panel_file_is_checked_before_the_layer_arms(tmp_path):
    """2026-12-15: runtime.set_fald_params refuses what is not the mode's FALD panel file (an unclassifiable file is no
    longer accepted), "" clears the file and switches the layer off, and layers.set cannot switch FALD ON without a
    valid file for the mode — the same checks as the interface (act::SetFaldEnabled / SetFaldPanelFile). The C++ also
    parses the whole file and checks its lattice against the display; the mock reads the header only."""
    server = MockDesktopLutServer()
    client = DesktopLutClient(transport=MockDesktopLutTransport(server))
    junk = _write_3d_cube(tmp_path / "not_a_panel.cube")
    bad = client.send(DesktopLutCommand("runtime.set_fald_params", {"monitor": 0, "mode": "HDR", "params_path": str(junk)}),
                      raise_on_error=False)
    assert bad.ok is False and bad.error == "params_path is not a valid FALD panel file"   # C++ text
    assert client.call("state.get", {}).result["layers"]["0:HDR"]["fald_params_path"] == ""   # nothing stored
    # no file for the mode: layers.set {fald: true} is refused and applies nothing of the call
    bad = client.send(DesktopLutCommand("layers.set", {"monitor": 0, "mode": "HDR", "fald": True, "white_balance": True}),
                      raise_on_error=False)
    assert bad.ok is False and bad.error == "fald needs a panel file for this mode (runtime.set_fald_params first)"
    st = client.call("state.get", {}).result["layers"]["0:HDR"]
    assert st["fald"] is False and st["white_balance"] is False
    pq = _write_fald_panel(tmp_path / "hdr_pq.bin", "pq")
    assert client.call("runtime.set_fald_params", {"monitor": 0, "mode": "HDR", "params_path": str(pq)}).ok
    st = client.call("state.get", {}).result["layers"]["0:HDR"]
    assert st["fald_refusal"] == "none" and st["fald_twin_drops"] == 0                   # off: never a refusal
    assert client.call("layers.set", {"monitor": 0, "mode": "HDR", "fald": True}).result["after"]["fald"] is True
    st = client.call("state.get", {}).result["layers"]["0:HDR"]
    assert st["fald_refusal"] == "none"
    pq.unlink()                                                                           # the file went away
    st = client.call("state.get", {}).result["layers"]["0:HDR"]
    assert st["fald"] is True and st["fald_refusal"] == "no_file"
    assert client.call("layers.set", {"monitor": 0, "mode": "HDR", "fald": True}).ok    # already on: left alone
    # "" clears the file and switches the layer off
    cl = client.call("runtime.set_fald_params", {"monitor": 0, "mode": "HDR", "params_path": ""})
    assert cl.ok and cl.result["params_path"] == "" and cl.result["transfer"] == "none" and cl.result["cleared"] is True
    st = client.call("state.get", {}).result["layers"]["0:HDR"]
    assert st["fald"] is False and st["fald_params_path"] == "" and st["fald_refusal"] == "none"
    # a missing key is still an error (only an explicit "" clears)
    bad = client.send(DesktopLutCommand("runtime.set_fald_params", {"monitor": 0, "mode": "HDR"}), raise_on_error=False)
    assert bad.ok is False and bad.error == "missing parameter: params_path"
    # the other mode's fit is refused by layers.set too (a file that was valid when set, re-exported for SDR since)
    gamma = _write_fald_panel(tmp_path / "hdr_then_sdr.bin", "pq")
    assert client.call("runtime.set_fald_params", {"monitor": 0, "mode": "HDR", "params_path": str(gamma)}).ok
    _write_fald_panel(gamma, "gamma")
    bad = client.send(DesktopLutCommand("layers.set", {"monitor": 0, "mode": "HDR", "fald": True}), raise_on_error=False)
    assert bad.ok is False and bad.error == "panel file transfer gamma (SDR fit) does not match mode HDR"
    for k, entry in client.call("state.get", {}).result["layers"].items():
        assert entry["fald_refusal"] in _FALD_REFUSAL_CODES, k


def test_fald_refusal_vocabulary_matches_cpp():
    """The fald_refusal codes: the C++ FaldRefusalCode table (src/fald_core_status.cpp), the spec's list and the
    mock's vocabulary are the same set; state.get sets fald_refusal + fald_twin_drops; set_fald_params clears on ""."""
    status = CPP_SERVER.parent / "fald_core_status.cpp"
    if not status.exists():
        pytest.skip(f"C++ FALD status source not found at {status}")
    src = status.read_text(encoding="utf-8", errors="replace")
    start = src.find("const char* FaldRefusalCode(")
    assert start != -1, "FaldRefusalCode not found in src/fald_core_status.cpp"
    body = src[start:src.find("\n}\n", start)]
    cpp_codes = set(re.findall(r'return\s+"([a-z_]+)"', body)) - {"unknown"}
    assert cpp_codes == set(_FALD_REFUSAL_CODES)
    spec_layers = _spec_methods()["state.get"]["result"]["layers"]
    for code in _FALD_REFUSAL_CODES:
        assert f"'{code}'" in spec_layers, code
    text = _cpp_text()
    assert 'l.set("fald_refusal"' in text and 'l.set("fald_twin_drops"' in text
    set_fald = _cpp_function_body(text, "void DoSetFaldParams(")
    assert "str.empty()" in set_fald and "fs.enabled = false" in set_fald
    layers = _cpp_function_body(text, "void DoLayersSet(")
    assert "CheckFaldPanelFileForPipe(" in layers
    assert "fald needs a panel file for this mode (runtime.set_fald_params first)" in layers


def test_monitor_and_mode_vocabulary_matches_cpp():
    """C++ ParseMonitorMode rejects unknown monitors and non-SDR/HDR modes; the mock
    used to accept anything, so a bad display mapping only failed on hardware."""
    client = DesktopLutClient(transport=MockDesktopLutTransport())
    resp = client.send(DesktopLutCommand("mhc.apply", {"monitor": 5, "mode": "SDR"}),
                       raise_on_error=False)
    assert resp.ok is False and "monitor index out of range" in (resp.error or "")
    resp = client.send(DesktopLutCommand("mhc.apply", {"monitor": 0, "mode": "ACM"}),
                       raise_on_error=False)
    assert resp.ok is False and "mode must be SDR or HDR" in (resp.error or "")
    # calibration.enter validates the same vocabulary (C++ routes it through ParseMonitorMode).
    resp = client.send(DesktopLutCommand(
        "calibration.enter", {"monitor": 9, "mode": "SDR", "dummy_icc_path": "x.icm"}),
        raise_on_error=False)
    assert resp.ok is False and "monitor index out of range" in (resp.error or "")


def test_reenter_keeps_the_original_restore_snapshot(tmp_path):
    """The regression that made a crashed run cost the user their setup (fable Phase 9 T2; C++
    src/calib_snapshot.h, mirrored here): DoEnterNeutral used to re-snapshot unconditionally, so
    entering while a stale session was active captured the already-CLEARED state and
    exit(restore_snapshot=True) handed back the neutral slate. The store keeps the FIRST capture
    of each display for the whole session."""
    ctrl = CalibrationController.mock()
    user_cube = _write_3d_cube(tmp_path / "user.cube")
    ctrl.set_3dlut(0, "SDR", str(user_cube))          # the user's pre-run setup

    first = ctrl.enter_neutral(0, "SDR", "C:/dlc/sRGB.icm")    # run 1 enters... and crashes (no exit)
    assert first["snapshot_retained"] is False                 # a fresh session captures
    second = ctrl.enter_neutral(0, "SDR", "C:/dlc/sRGB.icm")   # run 2 enters over the stale session
    assert second["snapshot_retained"] is True                 # ...and the ORIGINAL is kept
    assert second["snapshot_id"] == first["snapshot_id"]
    assert "cube_path" not in (ctrl.state().get("runtime", {}).get("0:SDR") or {})   # still cleared

    status = ctrl.calibration_status()
    assert [(c["monitor"], c["modes"]) for c in status["captures"]] == [(0, ["SDR"])]
    assert status["captures"][0]["age_s"] >= 0.0

    out = ctrl.exit_calibration(restore_snapshot=True)
    assert out["restored"] is True and out["unrestored"] == []
    assert [m["monitor"] for m in out["restored_monitors"]] == [0]
    assert ctrl.state()["runtime"]["0:SDR"]["cube_path"] == str(user_cube)   # not the slate


def test_reentering_the_other_mode_restores_both_modes(tmp_path):
    """The captured MODE set, not the last mode entered: a session that entered SDR and then
    HDR on the same display must put both modes' layers back (the old single slot remembered
    one mode, so the other mode's MHC was never reinstalled)."""
    ctrl = CalibrationController.mock()
    sdr_cube = _write_3d_cube(tmp_path / "sdr.cube")
    hdr_cube = _write_3d_cube(tmp_path / "hdr.cube")
    ctrl.set_3dlut(0, "SDR", str(sdr_cube))
    ctrl.set_3dlut(0, "HDR", str(hdr_cube))
    ctrl.set_layers(0, "HDR", white_balance=True)

    ctrl.enter_neutral(0, "SDR", "C:/dlc/sRGB.icm")
    again = ctrl.enter_neutral(0, "HDR", "C:/dlc/sRGB.icm")
    assert again["snapshot_retained"] is True
    assert ctrl.calibration_status()["captures"][0]["modes"] == ["SDR", "HDR"]

    out = ctrl.exit_calibration(restore_snapshot=True)
    assert out["restored_monitors"][0]["modes"] == ["SDR", "HDR"]
    state = ctrl.state()
    assert state["runtime"]["0:SDR"]["cube_path"] == str(sdr_cube)
    assert state["runtime"]["0:HDR"]["cube_path"] == str(hdr_cube)
    assert state["layers"]["0:HDR"]["white_balance"] is True


def test_a_new_session_after_an_apply_exit_snapshots_the_kept_state(tmp_path):
    """Every exit drops the captures, so a run that KEPT its calibrated state (exit without
    restore) is what the NEXT session protects — the previous session's pre-run capture must
    not resurface."""
    ctrl = CalibrationController.mock()
    calibrated = _write_3d_cube(tmp_path / "calibrated.cube")

    ctrl.enter_neutral(0, "SDR", "C:/dlc/sRGB.icm")
    ctrl.set_3dlut(0, "SDR", str(calibrated))            # run 1's result
    ctrl.exit_calibration(restore_snapshot=False)        # the apply path: keep it
    assert ctrl.calibration_status()["captures"] == []

    second = ctrl.enter_neutral(0, "SDR", "C:/dlc/sRGB.icm")
    assert second["snapshot_retained"] is False          # a new session, a new capture
    out = ctrl.exit_calibration(restore_snapshot=True)
    assert out["restored"] is True
    assert ctrl.state()["runtime"]["0:SDR"]["cube_path"] == str(calibrated)


def test_restore_without_a_session_restores_nothing_after_an_applied_run(tmp_path):
    """The 2026-09-27 bug: C++ `hasSnapshot` was never cleared, so after an applied full run a
    `3dlut-only --abort` in the SAME DesktopLUT process (a flow that never enters) restored the
    full run's PRE-RUN setup over the calibration the user had just accepted. Every exit now
    drops the captures: the abort restores nothing and says restored:false."""
    ctrl = CalibrationController.mock()
    old = _write_3d_cube(tmp_path / "old.cube")
    calibrated = _write_3d_cube(tmp_path / "calibrated.cube")
    ctrl.set_3dlut(0, "SDR", str(old))

    ctrl.enter_neutral(0, "SDR", "C:/dlc/sRGB.icm")      # full run
    ctrl.set_3dlut(0, "SDR", str(calibrated))
    ctrl.exit_calibration(restore_snapshot=False)        # applied

    out = ctrl.exit_calibration(restore_snapshot=True)   # 3dlut-only --abort: never entered
    assert out["restored"] is False and out["restored_monitors"] == []
    assert ctrl.state()["runtime"]["0:SDR"]["cube_path"] == str(calibrated)


def test_entering_a_second_monitor_in_one_session_is_a_new_capture(tmp_path):
    """`snapshot_retained` is per DISPLAY, not per session: a display this session has not
    captured yet is a genuine capture, and the restore covers both. The old single slot
    restored only the last monitor entered."""
    ctrl = CalibrationController.mock()
    cube_a = _write_3d_cube(tmp_path / "a.cube")
    cube_b = _write_3d_cube(tmp_path / "b.cube")
    ctrl.set_3dlut(0, "SDR", str(cube_a))
    ctrl.set_3dlut(1, "SDR", str(cube_b))

    assert ctrl.enter_neutral(0, "SDR", "C:/dlc/sRGB.icm")["snapshot_retained"] is False
    assert ctrl.enter_neutral(1, "SDR", "C:/dlc/sRGB.icm")["snapshot_retained"] is False
    out = ctrl.exit_calibration(restore_snapshot=True)
    assert out["restored"] is True
    assert sorted(m["monitor"] for m in out["restored_monitors"]) == [0, 1]
    runtime = ctrl.state()["runtime"]
    assert runtime["0:SDR"]["cube_path"] == str(cube_a)
    assert runtime["1:SDR"]["cube_path"] == str(cube_b)


def _cpp_function_body(text: str, signature: str) -> str:
    start = text.find(signature)
    assert start != -1, f"{signature} not found in the C++ IPC server"
    return text[start:text.find("\nvoid ", start + 1)]


def test_cpp_snapshot_store_is_cleared_only_by_exit():
    """Static pin on the C++ half the doctest cannot reach (the Win32 handlers): an enter must
    never drop the store (a thrown enter would otherwise lose a valid capture on the next
    enter — the old branch's `if (!active) Clear()`), and EVERY exit must drop it outside the
    restore branch (the 2026-09-27 stale-snapshot bug). The planning itself is doctested in
    tests/test_calib_snapshot.cpp."""
    text = _cpp_text()
    enter = _cpp_function_body(text, "void DoEnterNeutral(")
    exit_ = _cpp_function_body(text, "void DoExitCalibration(")
    assert "snapshots.Enter(" in enter
    assert "snapshots.Clear()" not in enter, "calibration.enter must not drop the snapshot store"
    assert "g_calib.hasSnapshot" not in text and "g_calib.snapshot =" not in text, "the single-slot snapshot is back"
    restore_branch = exit_[exit_.find("if (restore) {"):exit_.find("g_calib.active = false;")]
    assert "snapshots.Clear()" in exit_[exit_.find("g_calib.active = false;"):], (
        "calibration.exit must drop the captures on every exit, not only after a restore")
    assert "snapshots.Clear()" not in restore_branch
    assert "ApplyCalibRestoreStep(" in exit_, "a restore must go through the identity-keeping copy"
    header = (CPP_SERVER.parent / "calib_snapshot.h").read_text(encoding="utf-8", errors="replace")
    apply_body = header[header.find("inline std::vector<size_t> ApplyCalibRestoreStep("):]
    assert "RestoreCapturedSettings(live, cap.settings)" in apply_body[:apply_body.find("\n}")], (
        "ApplyCalibRestoreStep must copy through RestoreCapturedSettings (keeps the live identity fields)")


def test_enter_neutral_clears_only_the_calibrated_pair(tmp_path):
    """C++ DoEnterNeutral clears ONLY the calibrated mode:monitor pair's runtime layers
    (2026-08-14 field regression: enter cleared BOTH modes on the monitor and the
    apply-path exit restores nothing, so a clean HDR run permanently dropped the user's
    SDR runtime cube). Other pairs — the same monitor's other mode AND other monitors —
    must survive enter + apply-path exit untouched."""
    ctrl = CalibrationController.mock()
    sdr_cube = _write_3d_cube(tmp_path / "user_sdr.cube")
    hdr_cube = _write_3d_cube(tmp_path / "user_hdr.cube")
    mon1_cube = _write_3d_cube(tmp_path / "mon1_sdr.cube")
    ctrl.set_3dlut(0, "SDR", str(sdr_cube))
    ctrl.set_3dlut(0, "HDR", str(hdr_cube))
    ctrl.set_3dlut(1, "SDR", str(mon1_cube))

    ctrl.enter_neutral(0, "HDR", "C:/dlc/sRGB.icm")
    runtime = ctrl.state()["runtime"]
    assert "cube_path" not in (runtime.get("0:HDR") or {})                 # calibrated pair cleared
    assert (runtime.get("0:SDR") or {}).get("cube_path") == str(sdr_cube)  # other mode preserved
    assert (runtime.get("1:SDR") or {}).get("cube_path") == str(mon1_cube)  # other monitor preserved

    # A fresh build lands, the operator accepts: exit WITHOUT the snapshot restore.
    new_hdr = _write_3d_cube(tmp_path / "new_hdr.cube")
    ctrl.set_3dlut(0, "HDR", str(new_hdr))
    out = ctrl.exit_calibration(restore_snapshot=False)
    assert out["restored"] is False
    runtime = ctrl.state()["runtime"]
    assert (runtime.get("0:HDR") or {}).get("cube_path") == str(new_hdr)
    assert (runtime.get("0:SDR") or {}).get("cube_path") == str(sdr_cube)
    assert (runtime.get("1:SDR") or {}).get("cube_path") == str(mon1_cube)


def test_state_get_carries_contract_version_and_mismatch_helper():
    ctrl = CalibrationController.mock()
    state = ctrl.state()
    assert state["contract_version"] == CONTRACT_VERSION
    assert contract_version_mismatch(state) is None
    # Absent field = pre-versioning C++ build = compatible v1.
    assert contract_version_mismatch({"running": True}) is None
    assert contract_version_mismatch(None) is None
    msg = contract_version_mismatch({"contract_version": CONTRACT_VERSION + 1})
    assert msg and f"v{CONTRACT_VERSION + 1}" in msg and "update DLC" in msg
    msg = contract_version_mismatch({"contract_version": "banana"})
    assert msg and "unparseable" in msg


def test_grayscale_set_live_carries_decomposed_sliders_on_the_wire():
    """2026-08-14 HDR run defect 1: the solver decomposes luminance (main slider) from
    the chromatic differential (rgb balance), but only the composed deviations rode the
    wire — the DesktopLUT editor showed a zero main slider with the common mode pushed
    into all three RGB values. Pin the extended contract: grayscale_set_live carries
    luminance[] + rgb{r,g,b}[] per point ALONGSIDE deviations (back-compat), with the
    wire invariant deviations == luminance*rgb, and the mock maps luminance onto the
    points curve exactly as the C++ ApplyGrayscalePayload does."""
    ctrl = CalibrationController.mock()
    transport = ctrl.client.transport
    ctrl.apply_mhc(0, "HDR")   # the live preview needs an installed profile
    ctrl.grayscale_live_begin(0, "HDR")

    n = 10   # DesktopLUT accepts 10/20/32-point curves only
    points = [i / (n - 1) for i in range(n)]
    luminance = [1.05 if i == 4 else 1.0 for i in range(n)]
    rgb = {"r": [1.02 if i == 4 else 1.0 for i in range(n)],
           "g": [0.99 if i == 4 else 1.0 for i in range(n)], "b": [1.0] * n}
    deviations = {ch: [l * v for l, v in zip(luminance, rgb[ch])] for ch in ("r", "g", "b")}
    ctrl.grayscale_set_live(0, "HDR", n, points, deviations,
                            luminance=luminance, rgb=rgb)

    wire = [r for r in transport.requests if r.method == "mhc.grayscale_set_live"][-1]
    gs = wire.params["grayscale"]
    # HDR passes through unbridged: the decomposition arrives verbatim...
    assert gs["luminance"] == luminance
    assert gs["rgb"] == rgb
    # ...and the composed back-compat deviations satisfy the wire invariant exactly.
    for ch in ("r", "g", "b"):
        for i in range(n):
            assert gs["deviations"][ch][i] == pytest.approx(luminance[i] * rgb[ch][i])
    # Mock fidelity (mirrors C++ ApplyGrayscalePayload): the decomposition is stored and
    # luminance scales the points curve — what the editor's main slider displays.
    cg = ctrl.state()["mhc"]["0:HDR"]["correction_grayscale"]
    assert cg["luminance"] == luminance
    assert cg["rgb"] == rgb
    assert cg["editor_points"] == pytest.approx([p * l for p, l in zip(gs["points"], luminance)])

    # Legacy composed-only call still works (no decomposition on the wire).
    ctrl.grayscale_set_live(0, "HDR", n, points, deviations)
    wire = [r for r in transport.requests if r.method == "mhc.grayscale_set_live"][-1]
    assert "luminance" not in wire.params["grayscale"]
    assert "rgb" not in wire.params["grayscale"]


def test_grayscale_set_live_decomposed_sdr_bridge_keeps_invariant():
    """SDR: the decomposed curves are resampled onto DesktopLUT's sqrt-distributed
    signal slots the same way the composed deviations are, and the composed wire
    deviations are re-derived from the RESAMPLED pair — so deviations == luminance*rgb
    holds exactly per slot even after the bridge."""
    ctrl = CalibrationController.mock()
    ctrl.apply_mhc(0, "SDR")   # the live preview needs an installed profile
    ctrl.grayscale_live_begin(0, "SDR")
    m = 10   # DesktopLUT accepts 10/20/32-point curves only
    points = [(i / (m - 1)) ** 0.5 for i in range(m)]   # DLC's own signal grid, not DesktopLUT's
    luminance = [1.0 + 0.01 * (i % 3) for i in range(m)]
    rgb = {"r": [1.0 + 0.01 * (i % 2) for i in range(m)], "g": [1.0 - 0.01 * (i % 3 == 2) for i in range(m)],
           "b": [1.0 - 0.01 * (i % 2) for i in range(m)]}
    deviations = {ch: [l * v for l, v in zip(luminance, rgb[ch])] for ch in ("r", "g", "b")}
    ctrl.grayscale_set_live(0, "SDR", m, points, deviations,
                            luminance=luminance, rgb=rgb)
    wire = [r for r in ctrl.client.transport.requests
            if r.method == "mhc.grayscale_set_live"][-1]
    gs = wire.params["grayscale"]
    n = gs["point_count"]
    assert len(gs["luminance"]) == n and all(len(gs["rgb"][ch]) == n for ch in "rgb")
    # slots sit at signal t² (the SDR editor convention)
    assert gs["points"] == pytest.approx([(i / (n - 1)) ** 2 for i in range(n)])
    for ch in ("r", "g", "b"):
        for i in range(n):
            assert gs["deviations"][ch][i] == pytest.approx(
                gs["luminance"][i] * gs["rgb"][ch][i])


def test_cpp_grayscale_payload_reads_decomposed_sliders():
    """Static C++ pin: the grayscale payload parser (ApplyGrayscalePayload ->
    ipc_grayscale::GrayscaleFromPayload in src/ipc_grayscale.h, shared by the set_*_grayscale verbs,
    mhc.grayscale_set_live and runtime.set_grayscale_tweak) must parse the optional luminance[] +
    rgb{r,g,b} decomposition — removing it silently regresses the editor split back to common-mode
    R/G/B under a zero main slider."""
    text = _cpp_text()
    assert "ipc_grayscale::GrayscaleFromPayload" in text, \
        "ApplyGrayscalePayload no longer goes through ipc_grayscale::GrayscaleFromPayload"
    header = CPP_SERVER.parent / "ipc_grayscale.h"
    if not header.exists():
        pytest.skip(f"C++ grayscale payload header not found at {header}")
    htext = header.read_text(encoding="utf-8", errors="replace")
    m = re.search(r'inline\s+bool\s+GrayscaleFromPayload\([^)]*\)\s*\{(.*?)\n\}', htext, re.DOTALL)
    assert m, "GrayscaleFromPayload not found in src/ipc_grayscale.h"
    body = m.group(1)
    assert 'find("luminance")' in body, "C++ no longer reads the luminance[] decomposition"
    assert 'find("rgb")' in body, "C++ no longer reads the rgb{} decomposition"


def test_gamma_ramp_evidence_is_shaped_like_hardware():
    """The simulated panel reports a real (identity) ramp readback so enter-neutral's
    ramp-evidence branch is exercised under sim (was available:false — untestable)."""
    ctrl = CalibrationController.mock()
    ramp = ctrl.query_gamma_ramp(0)
    assert ramp["available"] is True and ramp["simulated"] is True
    assert ramp["gamma_ramp_loaded"] is False and ramp["vcgt_present"] is False
    # Out-of-range monitor mirrors the C++ unavailable path.
    ramp = ctrl.query_gamma_ramp(9)
    assert ramp["available"] is False and ramp["gamma_ramp_loaded"] is None


def test_enter_neutral_surfaces_stale_calibration_mode(tmp_path):
    """A previous run that never exited leaves calibration mode active. The stage must SAY so
    either way, and say the RIGHT thing: a server that keeps the original capture (fable Phase 9
    T2) still restores the user's setup, so the tell is low; see the helper tests below for the
    old-server and mismatch wordings."""
    from dlc.runs import create_run
    from dlc.stages import enter_neutral

    ctx = create_run("SDR", display="test", run_dir=tmp_path / "run")
    args = Namespace(run=ctx.root, monitor=0, mode="SDR", simulate=True, pipe="unused")

    first = enter_neutral.build(args, ctx)
    assert first.metrics["stale_calibration_mode"] is False
    assert first.metrics["snapshot_retained"] is False
    assert "stale_calibration_mode" not in [a.code for a in first.anomalies]

    second = enter_neutral.build(args, ctx)   # the crashed-run-then-rerun corner
    assert second.metrics["stale_calibration_mode"] is True
    assert second.metrics["snapshot_retained"] is True
    assert second.metrics["stale_session_mismatch"] == []
    stale = [a for a in second.anomalies if a.code == "stale_calibration_mode"]
    assert len(stale) == 1 and stale[0].severity == "low"
    assert "kept its ORIGINAL" in stale[0].detail
    # The evidence branch works through real (simulated-identity) ramp data now.
    assert second.metrics["gamma_ramp_loaded"] is False
    assert second.metrics["neutral_confirmed"] is True


def test_enter_neutral_flags_a_stale_session_on_another_monitor(tmp_path):
    """The stale session was on a DIFFERENT monitor: this enter is a new capture
    (snapshot_retained False), the other monitor is still cleared, and a COMMITTING exit would
    drop its capture — evidence the reader needs, so the mismatch is in the metrics and the
    tell is medium."""
    from dlc.runs import create_run
    from dlc.stages import enter_neutral

    ctx = create_run("SDR", display="test", run_dir=tmp_path / "run")
    enter_neutral.build(Namespace(run=ctx.root, monitor=1, mode="SDR", simulate=True, pipe="unused"), ctx)
    res = enter_neutral.build(Namespace(run=ctx.root, monitor=0, mode="SDR", simulate=True, pipe="unused"), ctx)
    assert res.metrics["snapshot_retained"] is False
    assert res.metrics["stale_session_mismatch"] and "monitor(s) [1]" in res.metrics["stale_session_mismatch"][0]
    stale = [a for a in res.anomalies if a.code == "stale_calibration_mode"]
    assert len(stale) == 1 and stale[0].severity == "medium"
    assert "COMMITTING exit" in stale[0].detail


def test_stale_tell_wording_old_server_mismatch_and_failed_enter():
    """The shared tell (stages/_common.assess_stale_calibration) against the three things it
    must keep apart: a server that predates the snapshot store (no snapshot_retained — its slot
    now holds the cleared state), a stale session on the other MODE of this monitor, and an
    enter that FAILED (nothing new was captured — the old wording claimed the slot now held
    the cleared state, which a failed enter cannot have done)."""
    from dlc.stages import _common

    old_stale = {"active": True, "state": {"monitor": 0, "mode": "SDR"}}      # no `captures`
    old = _common.assess_stale_calibration(old_stale, {"active": True}, monitor=0, mode="SDR")
    assert old["snapshot_retained"] is None and old["server_reports_captures"] is False
    assert old["severity"] == "medium" and "predating the snapshot store" in old["detail"]
    assert old["session_mismatch"] is False

    old_other = _common.assess_stale_calibration(old_stale, {"active": True}, monitor=1, mode="SDR")
    assert old_other["session_mismatch"] is True
    assert "lost their pipe snapshot" in old_other["detail"]
    # the slot now holds THIS monitor's genuine state — not "the cleared state"
    assert "now holds the cleared state" not in old_other["detail"]
    assert "THIS monitor's pre-enter state" in old_other["detail"]

    new_stale = {"active": True, "state": {"monitor": 0, "mode": "SDR"},
                 "captures": [{"monitor": 0, "captured_monitor": 0, "modes": ["SDR"], "age_s": 60.0}]}
    other_mode = _common.assess_stale_calibration(new_stale, {"snapshot_retained": True}, monitor=0, mode="HDR")
    assert other_mode["severity"] == "low" and other_mode["session_mismatch"] is True
    # captures never expire: the kept capture's age is part of the evidence
    assert other_mode["oldest_capture_age_s"] == 60.0 and "60 s old" in other_mode["detail"]
    assert other_mode["mismatch"] == ["the earlier session entered ['SDR'] on this monitor, this run is HDR"]
    assert "['HDR', 'SDR']" in other_mode["detail"]

    failed = _common.assess_stale_calibration(new_stale, None, monitor=0, mode="SDR")
    assert failed["severity"] == "medium" and failed["snapshot_retained"] is None
    assert "FAILED, so nothing new was captured" in failed["detail"]
    assert "now holds the cleared state" not in failed["detail"]

    # an enter that threw left a capture behind with the session inactive: still a stale session
    thrown = {"active": False, "state": None, "captures": new_stale["captures"]}
    kept = _common.assess_stale_calibration(thrown, {"snapshot_retained": True}, monitor=0, mode="SDR")
    assert kept["active"] is False and kept["severity"] == "low"
    assert "did not complete" in kept["detail"]

    gone = {"active": True, "captures": [{"monitor": None, "captured_monitor": 1, "modes": ["HDR"]}]}
    unresolved = _common.assess_stale_calibration(gone, {"snapshot_retained": False}, monitor=0, mode="SDR")
    assert unresolved["severity"] == "medium" and "cannot be resolved" in unresolved["detail"]
    # an unresolvable capture is not also claimed to be "put back too" by a restore
    assert "puts them back too" not in unresolved["detail"] and unresolved["session_mismatch"] is False

    assert _common.assess_stale_calibration(None, {"snapshot_retained": False}, monitor=0, mode="SDR") is None


def test_stale_session_probe_counts_a_capture_left_by_a_thrown_enter():
    """calibration.status can report captures while active=false (an enter that threw keeps its
    capture); the probe must treat that as a stale session, and a clean server as none."""
    from types import SimpleNamespace

    from dlc.stages import _common

    def probe(reply):
        return _common.stale_calibration_session(SimpleNamespace(calibration_status=lambda: reply))

    assert probe({"active": False, "state": None, "captures": []}) is None
    assert probe({"active": False, "state": None}) is None                     # an older server, idle
    assert probe({"active": False, "state": None, "captures": [{"monitor": 0, "modes": ["SDR"]}]}) is not None
    assert probe({"active": True, "state": {"monitor": 0, "mode": "SDR"}}) is not None

    def boom():
        raise OSError("pipe down")

    assert _common.stale_calibration_session(SimpleNamespace(calibration_status=boom)) is None


# --------------------------------------------------------------------------
# install-mhc: apply confirmation is judged from real evidence, never defaulted
# --------------------------------------------------------------------------
def _install_args(ctx) -> Namespace:
    return Namespace(run=ctx.root, monitor=0, mode="SDR", simulate=True, pipe="unused")


def _seed_mhc_params(ctx) -> None:
    from dlc.stages import _common
    state = _common.load_dlc_state(ctx)
    state["mhc_params"] = {
        "monitor": 0,
        "primaries": {"rx": 0.64, "ry": 0.33, "gx": 0.30, "gy": 0.60, "bx": 0.15, "by": 0.06},
        "white": {"x": 0.3127, "y": 0.3290},
        "base_grayscale": {"point_count": 10, "points": [(i / 9) ** 2 for i in range(10)],
                           "deviations": {ch: [1.0] * 10 for ch in ("r", "g", "b")}},
        "target_gamma": 2.2,
    }
    _common.save_dlc_state(ctx, state)


def test_install_mhc_confirms_apply_from_evidence(tmp_path):
    """Happy path: the simulator confirms with mhc.applied + profile_name and the stage
    reports both. fable Phase 9: the old install_ok ended with `applied.get("ok") is not
    False`, which is True for ANY dict — install_ok could literally never be False."""
    from dlc.runs import create_run
    from dlc.stages import install_mhc

    ctx = create_run("SDR", display="test", run_dir=tmp_path / "run")
    _seed_mhc_params(ctx)
    result = install_mhc.build(_install_args(ctx), ctx)
    assert result.metrics["applied"] is True
    assert result.metrics["verified"] is True
    assert result.metrics["profile_name"]          # simulated name now flows through


def test_install_mhc_flags_unconfirmed_apply(tmp_path, monkeypatch):
    """An ok apply response that does NOT confirm application (no applied, no
    profile_name) must read as NOT installed and raise an anomaly."""
    from dlc.runs import create_run
    from dlc.stages import _common, install_mhc

    class _EvasiveController:
        def calibration_status(self):
            return {"active": True}

        def set_primaries(self, *a, **k):
            return {}

        def set_white(self, *a, **k):
            return {}

        def set_base_grayscale(self, *a, **k):
            return {}

        def set_base_lut(self, *a, **k):
            return {}

        def set_correction_grayscale(self, *a, **k):
            return {}

        def apply_mhc(self, *a, **k):
            return {"monitor_mode": "0:SDR", "mhc": {}}   # ok, but nothing confirmed

        def verify_mhc(self, *a, **k):
            return {"verified": False}

    ctx = create_run("SDR", display="test", run_dir=tmp_path / "run")
    _seed_mhc_params(ctx)
    monkeypatch.setattr(_common, "make_controller", lambda args, ctx: _EvasiveController())
    result = install_mhc.build(_install_args(ctx), ctx)
    assert result.metrics["applied"] is False
    assert result.metrics["verified"] is False
    codes = [a.code for a in result.anomalies]
    assert "apply_unconfirmed" in codes and "verify_failed" in codes
    assert result.advice["default_policy_verdict"] == "investigate"


# --------------------------------------------------------------------------
# state.get correction_grayscale: the Design-B revert snapshot (Phase 9 T3)
# --------------------------------------------------------------------------
def test_cpp_state_get_exposes_correction_grayscale_on_mhc_entries():
    """The nested mhc-entry shape the top-level result-key check cannot see: HandleStateGet must
    emit correction_grayscale on every mhc entry, or the grayscale-wb revert silently degrades to
    clear-to-identity on hardware while passing in the simulator."""
    text = _cpp_text()
    start = text.find("void HandleStateGet(")
    assert start != -1, "HandleStateGet not found in the C++ IPC server"
    body = text[start:text.find("\nvoid ", start + 1)]
    assert 'e.set("correction_grayscale"' in body
    assert "GrayscaleJson(m.correctionGrayscale)" in body


def _cg_probe(state_result, *, monitor=0, mode="SDR"):
    """Drive Calibration._snapshot_correction_grayscale against a canned state.get result."""
    from types import SimpleNamespace

    from dlc.calibrate import Calibration

    holder = SimpleNamespace(controller=SimpleNamespace(state=lambda: state_result),
                             monitor=monitor, mode=mode, calib={})
    snap = Calibration._snapshot_correction_grayscale(holder)
    return snap, holder.calib.get("grayscale_wb_prior_source")


def test_mock_reports_the_identity_curve_for_a_display_without_a_correction():
    """Mirrors the C++ loader's initLinear / initLinearPQ fill: an applied MHC with no correction
    reports an identity curve, switched off — never an empty or missing block."""
    ctrl = CalibrationController.mock()
    for mode in ("SDR", "HDR"):
        ctrl.apply_mhc(0, mode)
    mhc = ctrl.state()["mhc"]
    sdr, hdr = mhc["0:SDR"]["correction_grayscale"], mhc["0:HDR"]["correction_grayscale"]
    assert sdr["enabled"] is False and sdr["point_count"] == 20
    assert sdr["points"] == pytest.approx([(i / 19) ** 2 for i in range(20)])
    assert hdr["points"] == pytest.approx([i / 19 for i in range(20)])
    assert all(v == 1.0 for col in sdr["deviations"].values() for v in col)


def test_a_luminance_scaled_curve_round_trips_exactly_through_the_raw_setter():
    """What state.get reports is what DesktopLUT stores — points already x luminance (the main
    slider), deviations = the balance — so handing it back VERBATIM reproduces the curve exactly.
    The bridged setter treats those points as DLC's signal x-grid and bends the curve; the
    reviewer measured ~0.0065 abs at slot 1 for a 1.05 main slider."""
    ctrl = CalibrationController.mock()
    ctrl.apply_mhc(0, "HDR")
    n = 10   # DesktopLUT accepts 10/20/32-point curves only
    grid = [i / (n - 1) for i in range(n)]
    lum = [1.0, 1.05, 1.03, 1.0, 0.98, 1.0, 1.0, 1.0, 1.0, 1.0]
    rgb = {"r": [1.0, 1.02] + [1.0] * (n - 2), "g": [1.0] * n, "b": [1.0, 0.97] + [1.0] * (n - 2)}
    devs = {ch: [l * v for l, v in zip(lum, rgb[ch])] for ch in "rgb"}
    for mode in ("SDR", "HDR"):
        ctrl.apply_mhc(0, mode)
        ctrl.grayscale_live_begin(0, mode)
        ctrl.grayscale_set_live(0, mode, n, grid, devs, luminance=lum, rgb=rgb)
        ctrl.grayscale_commit(0, mode)
        before = ctrl.state()["mhc"][f"0:{mode}"]["correction_grayscale"]
        ctrl.set_correction_grayscale_raw(0, mode, {"point_count": 10, "points": [i / 9 for i in range(10)],
                                                    "deviations": {ch: [1] * 10 for ch in "rgb"}})
        ctrl.set_correction_grayscale_raw(0, mode, before)
        after = ctrl.state()["mhc"][f"0:{mode}"]["correction_grayscale"]
        assert after["points"] == before["points"], mode
        assert after["deviations"] == before["deviations"], mode
        assert after["point_count"] == before["point_count"]
    # the raw setter sends ONLY the stored decomposition — never luminance/rgb (a second scale)
    wire = [r for r in ctrl.client.transport.requests if r.method == "mhc.set_correction_grayscale"][-1]
    assert set(wire.params) == {"monitor", "mode", "point_count", "points", "deviations"}
    # ...and the bridged path is NOT a round trip for a luminance-scaled SDR curve
    sdr = ctrl.state()["mhc"]["0:SDR"]["correction_grayscale"]
    ctrl.set_correction_grayscale(0, "SDR", sdr["point_count"], sdr["points"], sdr["deviations"])
    bridged = ctrl.state()["mhc"]["0:SDR"]["correction_grayscale"]
    assert max(abs(a - b) for a, b in zip(bridged["points"], sdr["points"])) > 1e-3


def test_layers_set_grayscale_drives_the_reported_enabled_bit():
    """C++ DoLayersSet writes correctionGrayscale.enabled — the bit state.get reports — and
    ApplyGrayscalePayload forces it on; the revert relies on both."""
    ctrl = CalibrationController.mock()
    ctrl.apply_mhc(0, "SDR")
    n = 10   # DesktopLUT accepts 10/20/32-point curves only
    ctrl.set_correction_grayscale(0, "SDR", n, [i / (n - 1) for i in range(n)],
                                  {"r": [1.01 if i == 4 else 1 for i in range(n)], "g": [1] * n, "b": [1] * n})
    assert ctrl.state()["mhc"]["0:SDR"]["correction_grayscale"]["enabled"] is True
    ctrl.set_layers(0, "SDR", grayscale=False)
    assert ctrl.state()["mhc"]["0:SDR"]["correction_grayscale"]["enabled"] is False
    ctrl.set_layers(0, "SDR", grayscale=True)
    assert ctrl.state()["mhc"]["0:SDR"]["correction_grayscale"]["enabled"] is True


def test_snapshot_correction_grayscale_keeps_the_wire_block_and_says_why_when_none():
    """The revert snapshot keeps exactly {enabled, point_count, points, deviations} (no mock test
    probes, nothing that would be re-sent as luminance), and 'empty', 'this build cannot tell me'
    and 'no entry' stay apart — only one of them is fixed by updating DesktopLUT."""
    ctrl = CalibrationController.mock()
    ctrl.apply_mhc(0, "SDR")
    ctrl.grayscale_live_begin(0, "SDR")
    n = 10   # DesktopLUT accepts 10/20/32-point curves only
    bump = [1.02 if i == 4 else 1.0 for i in range(n)]
    ctrl.grayscale_set_live(0, "SDR", n, [i / (n - 1) for i in range(n)],
                            {"r": bump, "g": [1] * n, "b": [1] * n},
                            luminance=bump,
                            rgb={"r": [1] * n, "g": [0.98 if i == 4 else 1 for i in range(n)], "b": [1] * n})
    snap, source = _cg_probe(ctrl.state())
    assert source == "prior"
    assert set(snap) == {"enabled", "point_count", "points", "deviations"}
    assert snap["points"] == ctrl.state()["mhc"]["0:SDR"]["correction_grayscale"]["points"]

    empty = {"mhc": {"0:SDR": {"applied": True, "correction_grayscale": {
        "enabled": False, "point_count": 20, "points": [], "deviations": {"r": [], "g": [], "b": []}}}}}
    assert _cg_probe(empty) == (None, "none")
    assert _cg_probe({"mhc": {"0:SDR": {"applied": True, "profile_name": "user.icm"}}}) == (None, "unsupported")
    assert _cg_probe({"mhc": {}}) == (None, "unreadable")


def test_grayscale_live_begin_needs_an_installed_profile():
    """The live preview IS the profile the commit installs (mhc_preview.h: identity scanout while the
    overlay applies it), so a mode with no installed MHC profile has nothing to preview: begin refuses,
    and works once a profile is applied."""
    ctrl = CalibrationController.mock()
    with pytest.raises(DesktopLutApiError, match="No MHC profile installed"):
        ctrl.grayscale_live_begin(0, "SDR")
    ctrl.apply_mhc(0, "SDR")
    ctrl.grayscale_live_begin(0, "SDR")
    ctrl.grayscale_cancel(0, "SDR")


def test_phase3b3b_contract_extensions_and_guards(tmp_path):
    """Contract extensions & Phase 3b-3b guards: identify, query_profiles, extended layers,
    directory rejection, headerless 1D cube, soft_clamp overflow, and 3dlut-only rollback."""
    import math
    import numpy as np
    from dlc.calibrate import _abort_restore, _rollback_restore, restore_inplace_cube
    from dlc.engine.lut_rbf import soft_clamp

    ctrl = CalibrationController.mock()
    # hook.set_routing identify
    id_res = ctrl.call("hook.set_routing", {"action": "identify"})
    assert id_res["reinjected"] is False and id_res["hook"]["routing"]["confirmed"] is True
    # windows.query_profiles returns simulated associations matching C++ object array format
    ctrl.apply_mhc(0, "SDR")
    qp = ctrl.query_profiles(0)
    assert qp["available"] is True and qp["hdr_active"] is False
    assert qp["sdr_profile"] and qp["active_profile"] == qp["sdr_profile"]
    assert qp["profiles"] == [{"mode": "SDR", "profile": qp["sdr_profile"]}]
    # controller.set_layers accepts bypass_* and refresh_trim
    ctrl.set_layers(0, "HDR", bypass_3dlut=True, refresh_trim=True)
    assert ctrl.state()["layers"]["0:HDR"]["bypass_3dlut"] is True
    assert ctrl.state()["layers"]["0:HDR"]["refresh_trim"] is True
    # runtime.set_3dlut rejects a directory; mhc.set_base_lut accepts a headerless 1D cube
    with pytest.raises(DesktopLutApiError, match="not a file"):
        ctrl.set_3dlut(0, "SDR", str(tmp_path))
    headerless = tmp_path / "hdrless.cube"
    headerless.write_text("0.0 0.0 0.0\n0.5 0.5 0.5\n1.0 1.0 1.0\n", encoding="utf-8")
    assert ctrl.set_base_lut(0, "SDR", str(headerless))["mhc"]["base_lut"]["cube_path"] == str(headerless)
    # soft_clamp does not overflow on huge or infinite values
    vals = np.array([-1e300, -1e50, -0.01, 0.0, 0.01, 1e50, 1e300, np.inf, -np.inf, np.nan])
    clamped = soft_clamp(vals, 0.05)
    assert np.all(np.isfinite(clamped[:-1]))
    assert clamped[0] == pytest.approx(-0.05, rel=1e-9)
    assert clamped[6] == pytest.approx(0.05, rel=1e-9)
    assert clamped[7] == pytest.approx(0.05, rel=1e-9)
    assert clamped[8] == pytest.approx(-0.05, rel=1e-9)
    assert math.isnan(clamped[9])
    # 3dlut-only rollback restores the prior cube when cube_installed=True
    prior_cube = _write_3d_cube(tmp_path / "prior.cube")
    new_cube = _write_3d_cube(tmp_path / "new.cube")
    ctrl.set_3dlut(0, "SDR", str(new_cube))
    calib_state = {
        "flow": "3dlut-only",
        "inplace_baseline": {"captured": True, "cube_path": str(prior_cube), "cube_installed": True},
    }
    code, payload = _abort_restore(ctrl, calib_state, monitor=0, mode="SDR", run_root=tmp_path)
    assert code == 0 and payload["status"] == "reverted"
    assert payload["inplace_restore"]["outcome"] == "restored"
    assert ctrl.state()["runtime"]["0:SDR"]["cube_path"] == str(prior_cube)
    # Already reverted -> second call is a no-op
    assert restore_inplace_cube(ctrl, calib_state, monitor=0, mode="SDR", why="again") is None
    # Same path via _rollback_restore when no prior cube existed -> clears 3D LUT
    ctrl.set_3dlut(0, "SDR", str(new_cube))
    calib_state2 = {
        "flow": "3dlut-only",
        "inplace_baseline": {"captured": True, "cube_path": None, "cube_installed": True},
    }
    rb = _rollback_restore(ctrl, calib_state2, monitor=0, mode="SDR", run_root=tmp_path, entered_calibration=False)
    assert rb["status"] == "rolled_back" and rb["inplace_restore"]["outcome"] == "restored"
    assert (ctrl.state()["runtime"].get("0:SDR") or {}).get("cube_path") is None
    # verify-only rollback restores candidate cube via _rollback_restore
    ctrl.set_3dlut(0, "SDR", str(new_cube))
    verify_state = {
        "flow": "verify-only",
        "verify_candidate": {
            "monitor": 0,
            "mode": "SDR",
            "installed": True,
            "prior_cube": str(prior_cube),
            "prior_enabled": True,
            "candidate_cube": str(new_cube),
        },
    }
    rb_verify = _rollback_restore(ctrl, verify_state, monitor=0, mode="SDR", run_root=tmp_path, entered_calibration=False)
    assert rb_verify["status"] == "rolled_back"
    assert rb_verify["verify_candidate"]["restored"] is True
    assert ctrl.state()["runtime"]["0:SDR"]["cube_path"] == str(prior_cube)
    # NamedPipeTransport loops on short raw writes
    from dlc.desktoplut_client import DesktopLutCommand, NamedPipeTransport

    class _ShortWritePipe:
        def __init__(self) -> None:
            self.written = bytearray()
            self._resp = b'{"ok":true,"result":{"pong":true}}\n'

        def __enter__(self) -> "_ShortWritePipe":
            return self

        def __exit__(self, *args: object) -> None:
            return None

        def write(self, data: memoryview) -> int:
            chunk = bytes(data[:7])
            self.written.extend(chunk)
            return len(chunk)

        def read(self, n: int) -> bytes:
            out, self._resp = self._resp[:n], self._resp[n:]
            return out

    fake_pipe = _ShortWritePipe()
    transport = NamedPipeTransport(r"\\.\pipe\test_short_write")
    transport._open_pipe = lambda: fake_pipe  # type: ignore[method-assign]
    resp = transport._request_blocking(DesktopLutCommand("state.get", {"monitor": 0}))
    assert resp.ok is True and resp.result == {"pong": True}
    assert fake_pipe.written == DesktopLutCommand("state.get", {"monitor": 0}).encode()


def test_calibration_exit_refuses_a_misspelt_key_and_keeps_the_session(tmp_path):
    """2026-12-14 (post-calibration note 5): an exit sent with `restore` instead of
    `restore_snapshot` answered restored:false AND dropped the captures, so the user's pre-run
    setup was gone. Server and mock now refuse any key but restore_snapshot (and a non-boolean
    value) before anything changes; the session is still there for a correct exit."""
    ctrl = CalibrationController.mock()
    user_cube = _write_3d_cube(tmp_path / "user.cube")
    ctrl.set_3dlut(0, "SDR", str(user_cube))
    ctrl.enter_neutral(0, "SDR", "C:/dlc/sRGB.icm")
    for bad in ({"restore": True}, {"restore_snapshot": "yes"}, {"restore_snapshot": 1},
                {"restore_snapshot": True, "monitor": 0}):
        with pytest.raises(DesktopLutApiError) as exc:
            ctrl.call("calibration.exit", bad)
        assert "nothing was changed" in str(exc.value)
        status = ctrl.calibration_status()
        assert status["active"] is True and [c["monitor"] for c in status["captures"]] == [0]
    out = ctrl.exit_calibration(restore_snapshot=True)
    assert out["restored"] is True
    assert ctrl.state()["runtime"]["0:SDR"]["cube_path"] == str(user_cube)
    assert ctrl.call("calibration.exit", {})["restored"] is False     # no params is still valid


def test_cpp_calibration_exit_validates_params_before_it_changes_anything():
    """Static pin on the C++ half: DoExitCalibration checks the keys and the value type and
    returns an error BEFORE CleanupActiveGsLive / the restore / dropping the captures."""
    body = _cpp_handler_bodies().get("calibration.exit")
    assert body is not None, "DoExitCalibration body not found"
    check = body.find('FirstUnknownKey(p, {"restore_snapshot"})')
    type_check = body.find("rv->type != JsonValue::Bool")
    first_change = min(i for i in (body.find("CleanupActiveGsLive()"), body.find("g_calib.snapshots"))
                       if i != -1)
    assert check != -1 and type_check != -1, "DoExitCalibration no longer refuses unknown keys"
    assert check < first_change and type_check < first_change
    assert body[check:first_change].count("return;") >= 2


_FALLBACK_KEYS = {"state", "why", "shown", "hardware_profile"}


def test_verify_mhc_fallback_shape_on_a_foreign_store():
    """maintenance.verify_mhc on a display whose colour store is another monitor's (C++ DoVerifyMhc +
    src/mhc_fallback.h): never verified, store not its own, and `fallback` carries exactly the spec's keys
    (the C++ sets the same four)."""
    ctrl = CalibrationController.mock()
    ctrl.enter_neutral(0, "SDR", "C:/dlc/sRGB.icm")
    ctrl.set_primaries(0, "SDR", {"rx": 0.64, "ry": 0.33, "gx": 0.30, "gy": 0.60, "bx": 0.15, "by": 0.06})
    ctrl.apply_mhc(0, "SDR")
    assert ctrl.verify_mhc(0, "SDR")["fallback"] is None
    server = ctrl.client.transport.server
    server.state.mhc_fallback["0:SDR"] = {"state": "software", "why": "", "shown": True, "hardware_profile": None}
    out = ctrl.verify_mhc(0, "SDR")
    assert out["verified"] is False and out["store"]["own"] is False
    assert set(out["fallback"]) == _FALLBACK_KEYS
    assert ctrl.verify_mhc(0, "HDR")["fallback"] is None             # SDR only
    body = _cpp_handler_bodies().get("maintenance.verify_mhc", "")
    assert set(re.findall(r'fbj\.set\("([^"]+)"', body)) == _FALLBACK_KEYS
    # `shown` is asked of the hook at verify time (the decision's cached value lags mhc.apply by the ack poll).
    assert "DwmHookMhcStandingShown(mon, false)" in body
    assert body.index("DwmHookMhcStandingShown(mon, false)") < body.index('fbj.set("shown"')
    spec = _spec_methods()["maintenance.verify_mhc"]["result"]["fallback"]
    assert all(k in spec for k in _FALLBACK_KEYS)


@pytest.mark.parametrize("fallback,verdict,code", [
    ({"state": "software", "why": "", "shown": True, "hardware_profile": None}, "measure_post_mhc", "applied_by_hook"),
    ({"state": "software", "why": "", "shown": False, "hardware_profile": None}, "investigate", "verify_failed"),
    ({"state": "not_applied", "why": "hook_down", "shown": False, "hardware_profile": None}, "investigate", "verify_failed"),
    ({"state": "stale", "why": "", "shown": False, "hardware_profile": "Vendor.icm"}, "investigate", "verify_failed"),
])
def test_install_mhc_reads_the_software_fallback(tmp_path, monkeypatch, fallback, verdict, code):
    """A profile the DWM hook draws (the display's store is foreign, hardware empty) is on screen: measure it, with
    a medium anomaly saying why Windows did not verify. Anything else on a foreign store stays a verify failure, with
    the fallback's state in the message."""
    from dlc.runs import create_run
    from dlc.stages import _common, install_mhc

    ctrl = CalibrationController.mock()
    ctrl.client.transport.server.state.mhc_fallback["0:SDR"] = fallback
    ctx = create_run("SDR", display="test", run_dir=tmp_path / "run")
    _seed_mhc_params(ctx)
    monkeypatch.setattr(_common, "make_controller", lambda args, ctx: ctrl)
    monkeypatch.setattr(install_mhc, "_sleep", lambda s: None)   # "software, not shown" re-asks: no real wait
    result = install_mhc.build(_install_args(ctx), ctx)
    assert result.metrics["applied"] is True and result.metrics["verified"] is False
    assert result.metrics["fallback"] == fallback
    codes = {a.code: a for a in result.anomalies}
    assert code in codes
    assert result.advice["default_policy_verdict"] == verdict
    if code == "verify_failed":
        assert fallback["state"] in codes[code].detail
    else:
        assert result.metrics["applied_by"] == "dwm_hook" and codes[code].severity == "medium"


def _flip_shown_after(ctrl, n_calls: int, key: str = "0:SDR"):
    """Wrap ctrl.verify_mhc: the hook acknowledges the stage (fallback.shown -> True) after `n_calls` reads, as the
    C++ does a frame or two after mhc.apply (kAckPollMs). Returns the list of results read."""
    reads: list = []
    real = ctrl.verify_mhc
    state = ctrl.client.transport.server.state

    def verify(mon, mode):
        out = real(mon, mode)
        reads.append(out)
        if len(reads) >= n_calls and key in state.mhc_fallback:
            state.mhc_fallback[key]["shown"] = True
        return out

    ctrl.verify_mhc = verify
    return reads


def test_install_mhc_waits_briefly_for_the_hook_to_draw(tmp_path, monkeypatch):
    """mhc.apply publishes the stage before dwm.exe has presented a frame with it: the first verify reads
    `software, shown: false`. The stage re-asks (bounded, sleep injected) and records the hook as the applier
    instead of a high-severity verify failure."""
    from dlc.runs import create_run
    from dlc.stages import _common, install_mhc

    ctrl = CalibrationController.mock()
    ctrl.client.transport.server.state.mhc_fallback["0:SDR"] = {
        "state": "software", "why": "", "shown": False, "hardware_profile": None}
    reads = _flip_shown_after(ctrl, 2)
    sleeps: list = []
    monkeypatch.setattr(install_mhc, "_sleep", sleeps.append)
    ctx = create_run("SDR", display="test", run_dir=tmp_path / "run")
    _seed_mhc_params(ctx)
    monkeypatch.setattr(_common, "make_controller", lambda args, ctx: ctrl)
    result = install_mhc.build(_install_args(ctx), ctx)
    assert len(reads) == 3                      # not shown, not shown, shown: stops at the first drawn read
    assert sleeps == [install_mhc.SHOWN_POLL_INTERVAL_S] * 2
    assert result.metrics["applied_by"] == "dwm_hook" and result.metrics["fallback"]["shown"] is True
    codes = {a.code for a in result.anomalies}
    assert "applied_by_hook" in codes and "verify_failed" not in codes
    assert result.advice["default_policy_verdict"] == "measure_post_mhc"


def test_settle_verify_is_bounded_and_touches_nothing_else():
    """Only "software, not shown" is re-read, at most SHOWN_POLL_ATTEMPTS times (about half a second in all); a
    verified profile, an absent fallback or any other fallback state costs no pipe call and no sleep."""
    from dlc.stages import install_mhc

    class Ctrl:
        def __init__(self, result):
            self.result, self.calls = result, 0

        def verify_mhc(self, mon, mode):
            self.calls += 1
            return self.result

    waiting = {"verified": False, "fallback": {"state": "software", "why": "", "shown": False}}
    sleeps: list = []
    c = Ctrl(waiting)
    assert install_mhc.settle_verify(c, 0, "SDR", waiting, sleep=sleeps.append) is waiting
    assert c.calls == install_mhc.SHOWN_POLL_ATTEMPTS
    assert sum(sleeps) == pytest.approx(install_mhc.SHOWN_POLL_ATTEMPTS * install_mhc.SHOWN_POLL_INTERVAL_S)
    assert sum(sleeps) <= 0.5 + 1e-9
    for done in ({"verified": True, "fallback": None},
                 {"verified": False, "fallback": None},
                 {"verified": False, "fallback": {"state": "software", "shown": True}},
                 {"verified": False, "fallback": {"state": "not_applied", "why": "hook_down", "shown": False}},
                 {"verified": False, "fallback": {"state": "stale", "shown": False}},
                 None):
        c, sleeps = Ctrl(done), []
        assert install_mhc.settle_verify(c, 0, "SDR", done, sleep=sleeps.append) is done
        assert c.calls == 0 and sleeps == []


def test_calibrate_install_digest_records_the_hook_as_applier(tmp_path, monkeypatch):
    """calibrate.py's build-install-mhc digest says who applied the profile when the software fallback is in play
    (after the same brief re-ask as the stage), and a normal run's digest keeps its shape (no new keys)."""
    from test_calibrate import _make
    from dlc.stages import install_mhc

    monkeypatch.setattr(install_mhc, "_sleep", lambda s: None)
    calib = _make(tmp_path, "fb_hook")
    state = calib.controller.client.transport.server.state
    state.mhc_fallback["0:SDR"] = {"state": "software", "why": "", "shown": False, "hardware_profile": None}
    _flip_shown_after(calib.controller, 2)
    calib.run("full")
    digest = calib.calib["stages"]["build-install-mhc"]["digest"]
    assert digest["verified"] is False
    assert digest["applied_by"] == "dwm_hook" and digest["fallback"]["state"] == "software"
    assert digest["fallback"]["shown"] is True

    plain = _make(tmp_path, "plain")
    plain.run("full")
    d = plain.calib["stages"]["build-install-mhc"]["digest"]
    assert d["verified"] is True and "fallback" not in d and "applied_by" not in d


_PANEL_HINT_KEYS = ("refresh_hz", "refresh_rational", "edid_luminance", "dxgi_luminance")


def test_query_monitors_carries_refresh_and_luminance_hints():
    """oled-plan F-B / F13: query_monitors reports the driven refresh rate, the EDID's declared HDR
    luminance (the panel's own word, never masked by our profile) and what DXGI reports now. The spec
    names each field, the C++ handler sets each one, the mock serves the same shape."""
    spec = _spec_methods()["windows.query_monitors"]["result"]["monitors"]
    for key in _PANEL_HINT_KEYS:
        assert key in spec, f"spec no longer describes {key}"
    body = _cpp_function_body(_cpp_text(), "void HandleQueryMonitors(")
    for key in _PANEL_HINT_KEYS:
        assert f'e.set("{key}"' in body, f"HandleQueryMonitors never sets {key}"
    for key in ("max_nits", "max_frame_average_nits", "min_nits", "max_full_frame_nits"):
        assert f'"{key}"' in body
    mons = CalibrationController.mock().client.call("windows.query_monitors", {}).result["monitors"]
    hdr, sdr = mons[0], mons[1]
    assert hdr["refresh_hz"] == pytest.approx(hdr["refresh_rational"]["numerator"]
                                              / hdr["refresh_rational"]["denominator"])
    assert set(hdr["edid_luminance"]) == {"max_nits", "max_frame_average_nits", "min_nits"}
    assert set(hdr["dxgi_luminance"]) == {"max_nits", "max_full_frame_nits", "min_nits"}
    assert "edid_luminance" not in sdr      # no CTA-861.3 block on an SDR-only panel: absent, not zero
