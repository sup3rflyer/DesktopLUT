"""Persistent dogegen patch-display daemon (live only).

The orchestrator's default :class:`~dlc.measure_loop.DogegenPresenter` spawns a fresh
dogegen window **per CLI invocation** — so a pause/resume respawns the window, which
flashes and loses any manual borderless-fullscreen (Alt+Enter). That makes accurate
10-bit (which *requires* a fullscreen window) impossible across the pause/resume flow,
and gives the operator no stable window to fullscreen.

This daemon fixes that: it starts **one** dogegen process (a single patch window the
operator Alt+Enters to borderless-fullscreen **once**) and serves ``window`` commands
over a local TCP socket, so the orchestrator drives that *same* persistent window across
every invocation — no respawn, no flash, fullscreen preserved. The orchestrator side is
:class:`dlc.measure_loop.SocketPresenter` (wired via ``dlc-calibrate --dogegen-server``).

Line protocol (ASCII, loopback only — this drives a local display, not a network):
  ``"<r> <g> <b>\\n"`` → show a full-field patch at those code values; reply ``"ok\\n"``
  ``"ping\\n"``        → reply ``"pong\\n"`` (liveness)
  ``"mode\\n"``        → reply ``"mode <SDR|HDR> <bits>\\n"`` (what the codes mean — the orchestrator refuses
                       a daemon whose mode / bit depth is not its run's)
  ``"window\\n"``      → reply ``"window <patch_size_pct> <area_pct>\\n"`` (the patch window: the
                       ``--patch-size`` linear % of the short side + the resulting % of the screen
                       AREA, 100 = full field). An older daemon answers ``err bad command …``; the
                       orchestrator then records the window as unknown.
  ``"quit\\n"``        → quit dogegen + stop the daemon; reply ``"bye\\n"``
Code values are in the daemon's dogegen bit depth (``mode 8`` → 0..255, ``mode 10`` →
0..1023), so it MUST be started at the same ``--bit-depth`` the calibration run uses.

Run:  ``python -m dlc.dogegen_server --bit-depth 10 --port 28930``
"""

from __future__ import annotations

import argparse
import socket
import time
from pathlib import Path
from typing import Callable, Optional, Tuple

from .dogegen import DogegenPatchDisplay
from .dogegen_resolve import ResolveDogegen
from .dogegen_window import Rect, place_dogegen, resolve_monitor_rect


def parse_shapes_command(cmd: str) -> list:
    """Parse ``shapes r g b x y cx cy [; r g b x y cx cy ...]`` into a list of
    ``((r, g, b), (x, y, cx, cy))`` shapes (painter's order). Raises ``ValueError`` on
    malformed input. Geometry is normalized [0, 1]; code values are at the daemon's depth."""
    body = cmd.strip()[len("shapes"):].strip()
    if not body:
        raise ValueError("shapes: no rectangles given")
    shapes = []
    for chunk in body.split(";"):
        parts = chunk.split()
        if len(parts) != 7:
            raise ValueError(f"shapes: expected 'r g b x y cx cy', got {chunk.strip()!r}")
        r, g, b = (int(p) for p in parts[:3])
        x, y, cx, cy = (float(p) for p in parts[3:])
        for v in (x, y, cx, cy):
            if not (0.0 <= v <= 1.0):
                raise ValueError(f"shapes: geometry out of [0,1]: {chunk.strip()!r}")
        shapes.append(((r, g, b), (x, y, cx, cy)))
    return shapes


def shapes_to_stdin_pattern(shapes) -> str:
    """Translate a shapes list into dogegen's stdin pattern grammar: a ``;``-separated list of
    ``window``/``draw`` commands, painted in order (a new pattern replaces the old one). A
    full-field shape becomes ``window 100 r g b``; any other rectangle becomes
    ``draw x0 y0 x1 y1 r g b`` in Direct3D NDC (top-left = −1 1, bottom-right = 1 −1)."""
    parts = []
    for (r, g, b), (x, y, cx, cy) in shapes:
        if x <= 0.0 and y <= 0.0 and cx >= 1.0 and cy >= 1.0:
            parts.append(f"window 100 {int(r)} {int(g)} {int(b)}")
        else:
            x0 = 2.0 * x - 1.0; x1 = 2.0 * (x + cx) - 1.0
            y0 = 1.0 - 2.0 * y; y1 = 1.0 - 2.0 * (y + cy)
            parts.append(f"draw {x0:.6f} {y0:.6f} {x1:.6f} {y1:.6f} {int(r)} {int(g)} {int(b)}")
    return "; ".join(parts)


def window_area_pct(patch_size: int, monitor_rect: Optional[Rect] = None) -> float:
    """The % of the screen AREA a ``--patch-size`` window covers. ``patch_size`` is a LINEAR % of
    the monitor's short side (a centered square of ``min(w, h) * size / 100`` px — the daemon's /
    patch_presenter's convention); 100 or more = full field = 100.0. Uses the monitor's rect when
    known, else a 16:9 aspect fallback (the same fallback the Resolve geometry uses). E.g. 10 →
    0.5625 % and 42 → ≈ 9.92 % (the TV-cal "10 % window") of a 16:9 screen."""
    if patch_size >= 100:
        return 100.0
    if monitor_rect is not None and monitor_rect[2] > 0 and monitor_rect[3] > 0:
        w, h = float(monitor_rect[2]), float(monitor_rect[3])
    else:
        w, h = 3840.0, 2160.0
    side = min(w, h) * max(0, patch_size) / 100.0
    return round(100.0 * side * side / (w * h), 4)


def patch_size_for_area(area_pct: float, monitor_rect: Optional[Rect] = None) -> int:
    """Inverse of :func:`window_area_pct`: the ``--patch-size`` (linear % of the short side) whose
    centered square covers ``area_pct`` % of the screen (rounded; ≥ 100 area → 100). 10 → 42 on
    a 16:9 screen."""
    if area_pct >= 100:
        return 100
    if monitor_rect is not None and monitor_rect[2] > 0 and monitor_rect[3] > 0:
        w, h = float(monitor_rect[2]), float(monitor_rect[3])
    else:
        w, h = 3840.0, 2160.0
    side = (max(0.0, float(area_pct)) / 100.0 * w * h) ** 0.5
    return max(1, min(100, int(round(100.0 * side / min(w, h)))))


def daemon_defaults(panel: Optional[str], patch_size: Optional[int], idle_level: Optional[str],
                    monitor_rect: Optional[Rect] = None) -> tuple[int, str]:
    """The daemon's ``(patch_size, idle_level)`` when the command line leaves them out, by the
    panel's light source (``--panel``). An emissive panel idles on black and is measured in the
    10 % window (a full field is dimmed by its power limiter and a mid-grey idle is wear); anything
    else, and no ``--panel`` at all, keeps full field and the mid-grey idle. A value given on the
    command line always wins."""
    emissive = str(panel or "").strip().lower() == "emissive"
    if patch_size is None:
        if emissive:
            from .panel_emission import EMISSIVE_WINDOW_AREA_PCT
            patch_size = patch_size_for_area(EMISSIVE_WINDOW_AREA_PCT, monitor_rect)
        else:
            patch_size = 100
    if idle_level is None:
        idle_level = "black" if emissive else "mid"
    return int(patch_size), str(idle_level)


def window_reply(patch_size: int, monitor_rect: Optional[Rect] = None) -> str:
    """The ``window`` command's reply line: ``window <patch_size_pct> <area_pct>``."""
    return f"window {int(patch_size)} {window_area_pct(patch_size, monitor_rect):.4f}"


def dispatch(cmd: str, *, show: Callable[[int, int, int], None],
             show_shapes: Optional[Callable[[list], None]] = None,
             mode_info: Optional[str] = None,
             window_info: Optional[str] = None) -> Tuple[str, bool]:
    """Handle one protocol line. Returns ``(reply, keep_running)``; ``reply`` empty ⇒
    send nothing. ``show(r, g, b)`` paints a full-field patch; ``show_shapes(shapes)`` paints
    an ordered rectangle list (``shapes …`` lines — Resolve transport only; ``None`` ⇒ the
    command is refused); ``mode_info`` is the ``mode`` reply (``"mode SDR 8"``); ``window_info``
    is the ``window`` reply (:func:`window_reply`). Pure of any socket/dogegen detail so it is
    unit-testable."""
    cmd = cmd.strip()
    if not cmd:
        return ("", True)
    if cmd == "ping":
        return ("pong", True)
    if cmd == "mode":
        return (mode_info or "err mode unknown", True)
    if cmd == "window":
        return (window_info or "err window unknown", True)
    if cmd == "quit":
        return ("bye", False)
    if cmd.split(None, 1)[0] == "shapes":
        if show_shapes is None:
            return ("err shapes unsupported on this transport (needs Resolve)", True)
        try:
            shapes = parse_shapes_command(cmd)
        except ValueError as exc:
            return (f"err {exc}", True)
        show_shapes(shapes)
        return ("ok", True)
    parts = cmd.split()
    if len(parts) == 3 and all(p.lstrip("-").isdigit() for p in parts):
        r, g, b = (int(p) for p in parts)
        show(r, g, b)
        return ("ok", True)
    return (f"err bad command: {cmd!r}", True)


def serve(*, dogegen_path: str, mode: str, bit_depth: int, host: str, port: int,
          patch_size: int = 100, monitor_rect: Optional[Rect] = None,
          auto_fullscreen: bool = True, resolve: bool = True,
          resolve_port: int = 20002, idle_level: str = "mid") -> None:
    """Start one dogegen window and serve patch commands until ``quit`` (blocking).

    The window is borderless-fullscreened automatically onto ``monitor_rect`` (the persistent
    daemon exists for the fullscreen HDR path — fullscreen avoids mini-LED local-dimming
    contamination of a windowed patch). Composited HDR does NOT lose bit depth: the DWM composites
    HDR (and ACM SDR) in FP16, preserving 10-bit, so a forced-composition DWM hook is not a
    bit-depth gate here — only a legacy (non-ACM) 8-bit SDR desktop would need the compositor
    bypass to keep 10-bit. When ``monitor_rect`` is ``None`` the window lands on dogegen's own
    monitor (the Windows primary);
    pass the DLC target monitor's rect to hit a non-primary panel. If auto-placement fails, fall
    back to the manual Alt+Enter prompt.

    **Resolve is the DEFAULT transport** (``resolve=True``): the daemon drives dogegen over its
    **Resolve TPG protocol** (:mod:`dlc.dogegen_resolve`). ``resolve=False`` (``--stdin``) reverts
    to the legacy stdin ``window`` path, which deterministically stalls dogegen's present pipeline
    under a long continuous full-field HDR session (a display freeze at ~23 min, ~12 min with the
    DWM hook forcing composition) — reproduced across dogegen builds, no handle leak, no GPU TDR;
    keep it only for debugging. The Resolve path (what ColourSpace/DisplayCAL/Calman drive for
    hours) does not freeze; HW-validated 28 min clean. The daemon exists for the fullscreen
    10-bit/HDR path, which is exactly where the freeze bites — hence Resolve as the default. The
    orchestrator-facing line protocol on ``host:port`` is identical either way; only how the daemon
    talks to dogegen changes.

    ``idle_level`` is the BOOT patch (what the window shows before the first run connects):
    ``"mid"`` (default — today's 50 % mid-grey) or ``"black"`` (code 0 — the burn-in-safe idle for
    an OLED). The ``window`` command reports ``patch_size`` + its screen-area % to the run."""
    idle_level = "black" if str(idle_level).lower() == "black" else "mid"
    window_info = window_reply(patch_size, monitor_rect)

    # Bind and listen BEFORE spawning dogegen so a port collision fails cleanly without orphaning a window.
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    try:
        srv.bind((host, port))
        srv.listen(1)
        srv.settimeout(1.0)
    except Exception:
        srv.close()
        raise

    def teardown() -> None:
        pass

    try:
        if resolve:
            # patch_size is a LINEAR percent of the monitor's short side (matches
            # patch_presenter's convention): the patch is a centered square of
            # min(w,h)*size/100 pixels. 100 (or more) = full-field, the mini-LED
            # default. A windowed patch (e.g. 42 ≈ 10% of a 16:9 screen's AREA — the
            # TV-cal "10% window") is what OLED/ABL panels need.
            geometry = None
            if patch_size < 100:
                if monitor_rect is not None:
                    w, h = float(monitor_rect[2]), float(monitor_rect[3])   # Rect = (x, y, w, h)
                else:
                    w, h = 3840.0, 2160.0     # aspect fallback; geometry is normalized anyway
                side = min(w, h) * patch_size / 100.0
                cx, cy = side / w, side / h
                geometry = ((1.0 - cx) / 2.0, (1.0 - cy) / 2.0, cx, cy)
                print(f"[dogegen-server] windowed patch: {patch_size}% of short side "
                      f"(geometry x={geometry[0]:.4f} y={geometry[1]:.4f} cx={cx:.4f} cy={cy:.4f})",
                      flush=True)
            rdg = ResolveDogegen(Path(dogegen_path), is_hdr=(mode.upper() == "HDR"),
                                 bits=bit_depth, port=resolve_port, geometry=geometry)
            teardown = rdg.close
            proc = rdg.start()                 # we listen, launch dogegen, accept its connection
            print(f"[dogegen-server] dogegen up via Resolve ({rdg.startup_command}) pid {proc.pid}",
                  flush=True)
            boot = 0 if idle_level == "black" else ((1 << bit_depth) - 1) // 2
            rdg.show(boot, boot, boot)         # first pattern switches dogegen into the target depth/HDR
            time.sleep(1.0)                    # let the mode switch + swapchain settle before fullscreen

            def show(r: int, g: int, b: int) -> None:
                rdg.show(r, g, b)

            show_shapes = rdg.show_shapes
        else:
            disp = DogegenPatchDisplay(Path(dogegen_path), mode, bit_depth=bit_depth)
            proc = disp.start()  # the D3D11 patch window appears on the primary display

            def _stdin_teardown() -> None:
                try:
                    disp.send(proc, "quit", settle_seconds=0.1)
                    proc.wait(timeout=2)
                except Exception:  # noqa: BLE001
                    try:
                        proc.terminate()
                    except Exception:  # noqa: BLE001
                        pass

            teardown = _stdin_teardown
            print(f"[dogegen-server] dogegen up ({disp.startup_mode}) pid {proc.pid}", flush=True)

            def show(r: int, g: int, b: int) -> None:
                disp.send(proc, f"window {patch_size} {r} {g} {b}", settle_seconds=0.0)

            def show_shapes(shapes) -> None:
                # The stdin path is the ONLY transport that draws an arbitrary rectangle list: the
                # Resolve XML parser takes just the first <rectangle> after the background (HW-seen
                # 2026-09-10: a 3-shape frame rendered like its first two).
                disp.send(proc, shapes_to_stdin_pattern(shapes), settle_seconds=0.0)

            if idle_level == "black":
                show(0, 0, 0)                  # burn-in-safe boot patch (mid keeps dogegen's own start)

        placed = place_dogegen(proc.pid, rect=monitor_rect, fullscreen=True) if auto_fullscreen \
            else {"ok": False, "reason": "auto-fullscreen disabled"}
        if placed.get("ok"):
            print(f"[dogegen-server] auto-fullscreened the patch window at {placed['rect']} "
                  f"(hwnd {placed['hwnd']})", flush=True)
        else:
            print(f"[dogegen-server] auto-fullscreen unavailable ({placed.get('reason')})", flush=True)
            print("[dogegen-server] >>> click the patch window and press Alt+Enter to FULLSCREEN it "
                  "on monitor 0, then leave it <<<", flush=True)

        print(f"[dogegen-server] listening on {host}:{port}", flush=True)
        running = True
        while running:
            try:
                conn, _ = srv.accept()             # one orchestrator invocation per connection
            except socket.timeout:
                continue
            with conn:
                buf = b""
                done = False
                while not done:
                    try:
                        data = conn.recv(4096)
                    except (ConnectionResetError, ConnectionAbortedError, OSError):
                        break                  # client died / abruptly closed (e.g. killed mid-run);
                                               # treat like a disconnect — KEEP dogegen, accept the next run
                    if not data:
                        break                  # client gone (graceful); KEEP dogegen, accept the next run
                    buf += data
                    if len(buf) > 65536:
                        try:
                            conn.sendall(b"err line too long\n")
                        except OSError:
                            pass
                        break
                    while b"\n" in buf:
                        line, buf = buf.split(b"\n", 1)
                        try:
                            reply, keep = dispatch(line.decode("ascii", "ignore"), show=show,
                                                   show_shapes=show_shapes,
                                                   mode_info=f"mode {str(mode).upper()} {int(bit_depth)}",
                                                   window_info=window_info)
                        except OSError as exc:
                            # The dogegen child died (broken stdin pipe) — report it cleanly to the
                            # client instead of crashing the daemon, so the caller gets a clear error
                            # (not an empty ack) and the daemon stays up to accept a restart.
                            reply, keep = (f"err dogegen unavailable: {exc}", True)
                        if reply:
                            try:
                                conn.sendall((reply + "\n").encode("ascii"))
                            except (ConnectionResetError, ConnectionAbortedError, OSError):
                                # Client closed between its command and our ack (HW-seen
                                # 2026-09-10: a probe's final idle frame + immediate close took
                                # the daemon down). Same policy as a recv failure: KEEP dogegen,
                                # accept the next run.
                                break
                        if not keep:
                            running = False
                            done = True
                            break
    finally:
        teardown()
        srv.close()
        print("[dogegen-server] stopped", flush=True)


def _parse_rect_arg(s: str) -> Optional[Rect]:
    """Parse a ``--monitor-rect`` value ``"x,y,w,h"`` into a rect tuple (or ``None``)."""
    try:
        parts = [int(p) for p in s.replace(" ", "").split(",")]
    except ValueError:
        return None
    return (parts[0], parts[1], parts[2], parts[3]) if len(parts) == 4 else None


def _rect_for_monitor(index: int) -> Optional[Rect]:
    """Best-effort resolve the DLC target monitor's bounds via the DesktopLUT pipe. Returns
    ``None`` (and the caller falls back to the window's current monitor) if the pipe is down."""
    try:
        from .controller import CalibrationController
        monitors = (CalibrationController.connect().query_monitors() or {}).get("monitors")
        return resolve_monitor_rect(monitors, index)
    except Exception:  # noqa: BLE001 - advisory; never block the daemon on a pipe hiccup
        return None


def main(argv=None) -> int:  # pragma: no cover - live wiring
    ap = argparse.ArgumentParser(prog="dlc-dogegen-server",
                                 description="Persistent dogegen patch-window daemon")
    ap.add_argument("--dogegen", default="third_party/dogegen/dogegen.exe")
    ap.add_argument("--mode", default="SDR")
    ap.add_argument("--bit-depth", type=int, default=8, dest="bit_depth")
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=28930)
    ap.add_argument("--panel", choices=("backlit", "emissive"), default=None,
                    help="The panel's light source. It sets the defaults of --patch-size and "
                         "--idle-level: emissive (OLED) = the 10%% window and a black idle; backlit "
                         "or not given = full field and a mid-grey idle.")
    ap.add_argument("--patch-size", type=int, default=None, dest="patch_size",
                    help="Patch window as a LINEAR %% of the monitor's short side (default 100 = full "
                         "field; with --panel emissive the 10%% window). 42 ≈ 10%% of a 16:9 "
                         "screen's AREA — the window an OLED/ABL panel needs (a full-field patch is "
                         "dimmed by its power limiter). Reported to the run via the 'window' command.")
    ap.add_argument("--idle-level", choices=("mid", "black"), default=None, dest="idle_level",
                    help="Boot patch shown before the first run connects: mid (default, 50%% grey) "
                         "or black (burn-in-safe idle for an OLED; the default with --panel emissive).")
    ap.add_argument("--monitor", type=int, default=None,
                    help="DLC target monitor index; auto-fullscreen lands the window on this "
                         "panel (rect resolved over the DesktopLUT pipe). Use for a non-primary target.")
    ap.add_argument("--monitor-rect", default=None, dest="monitor_rect",
                    help='Explicit target bounds "x,y,w,h" (overrides --monitor; no pipe needed).')
    ap.add_argument("--no-auto-fullscreen", action="store_false", dest="auto_fullscreen",
                    help="Disable auto-fullscreen and prompt for a manual Alt+Enter instead.")
    ap.add_argument("--stdin", action="store_false", dest="resolve",
                    help="Drive dogegen over the legacy stdin 'window' path instead of the Resolve "
                         "TPG protocol (Resolve is the DEFAULT). The stdin path freezes dogegen's "
                         "present pipeline on long HDR sessions (~12-23 min) — use only for debugging.")
    ap.add_argument("--resolve-port", type=int, default=20002, dest="resolve_port",
                    help="TCP port the daemon listens on for dogegen's Resolve connection (default 20002).")
    a = ap.parse_args(argv)
    rect: Optional[Rect] = None
    if a.monitor_rect:
        rect = _parse_rect_arg(a.monitor_rect)
    elif a.monitor is not None:
        rect = _rect_for_monitor(a.monitor)
    patch_size, idle_level = daemon_defaults(a.panel, a.patch_size, a.idle_level, rect)
    serve(dogegen_path=a.dogegen, mode=a.mode, bit_depth=a.bit_depth,
          host=a.host, port=a.port, patch_size=patch_size,
          monitor_rect=rect, auto_fullscreen=a.auto_fullscreen,
          resolve=a.resolve, resolve_port=a.resolve_port, idle_level=idle_level)
    return 0


if __name__ == "__main__":  # pragma: no cover
    raise SystemExit(main())
