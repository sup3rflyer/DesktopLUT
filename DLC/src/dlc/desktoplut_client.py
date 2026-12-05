"""Client contract for DesktopLUT's local calibration API."""

from __future__ import annotations

import ctypes
import json
import os
import queue
import threading
import time
from dataclasses import asdict, dataclass
from pathlib import Path
from typing import Any, Callable, Protocol

if os.name == "nt":
    import msvcrt

    _KERNEL32 = ctypes.WinDLL("kernel32", use_last_error=True)
    _KERNEL32.CreateFileW.argtypes = [
        ctypes.c_wchar_p, ctypes.c_uint32, ctypes.c_uint32, ctypes.c_void_p,
        ctypes.c_uint32, ctypes.c_uint32, ctypes.c_void_p,
    ]
    _KERNEL32.CreateFileW.restype = ctypes.c_void_p
    _KERNEL32.CloseHandle.argtypes = [ctypes.c_void_p]
    _KERNEL32.CloseHandle.restype = ctypes.c_int
    _KERNEL32.WaitNamedPipeW.argtypes = [ctypes.c_wchar_p, ctypes.c_uint32]
    _KERNEL32.WaitNamedPipeW.restype = ctypes.c_int
    _INVALID_HANDLE_VALUE = ctypes.c_void_p(-1).value
    _GENERIC_READ = 0x80000000
    _GENERIC_WRITE = 0x40000000
    _OPEN_EXISTING = 3


DEFAULT_PIPE_NAME = r"\\.\pipe\DesktopLUT.Calibration"
MAX_RESPONSE_BYTES = 4 * 1024 * 1024

# The wire-contract version DLC speaks (the API spec's `version`). Servers advertise
# theirs in the `state.get` result; a server that omits it predates the field
# (kCalibrationContractVersion, fable Phase 9 T1) and is treated as v1. Bump ONLY for a
# change a tolerant client cannot absorb — and in lockstep with the C++ constant;
# additive fields never require a bump.
CONTRACT_VERSION = 1


def contract_version_mismatch(state_result: Any) -> str | None:
    """Return a human-readable mismatch description, or ``None`` when compatible.

    ``state_result`` is a ``state.get`` result payload. An absent field means a
    pre-versioning server and is compatible by definition (v1). This exists so a
    future contract bump surfaces at preflight as a clear "update DLC / update
    DesktopLUT" message instead of a cryptic ``unknown method`` mid-run.
    """
    if not isinstance(state_result, dict):
        return None
    raw = state_result.get("contract_version")
    if raw is None:
        return None
    try:
        version = int(raw)
    except (TypeError, ValueError):
        return f"DesktopLUT reported an unparseable contract_version {raw!r} (DLC speaks v{CONTRACT_VERSION})"
    if version == CONTRACT_VERSION:
        return None
    newer = "update DLC" if version > CONTRACT_VERSION else "update DesktopLUT"
    return (f"DesktopLUT speaks calibration-API contract v{version} but DLC expects "
            f"v{CONTRACT_VERSION} — {newer} before running (mismatched methods would "
            "otherwise surface as 'unknown method' mid-run)")


@dataclass(frozen=True)
class DesktopLutCommand:
    method: str
    params: dict[str, Any] | None = None

    def as_dict(self) -> dict[str, Any]:
        return {"method": self.method, "params": self.params or {}}

    def encode(self) -> bytes:
        return encode_message(self.as_dict())


@dataclass(frozen=True)
class DesktopLutResponse:
    ok: bool
    result: dict[str, Any] | None = None
    error: str | None = None

    def as_dict(self) -> dict[str, Any]:
        return asdict(self)

    @classmethod
    def from_dict(cls, payload: dict[str, Any]) -> "DesktopLutResponse":
        return cls(
            ok=bool(payload.get("ok")),
            result=payload.get("result"),
            error=payload.get("error"),
        )


class DesktopLutApiError(RuntimeError):
    """Raised when DesktopLUT returns an error response."""


class DesktopLutTransport(Protocol):
    def request(self, command: DesktopLutCommand) -> DesktopLutResponse:
        ...


def encode_message(payload: dict[str, Any]) -> bytes:
    return (json.dumps(payload, separators=(",", ":")) + "\n").encode("utf-8")


def decode_message(line: bytes | str) -> dict[str, Any]:
    if isinstance(line, bytes):
        line = line.decode("utf-8")
    return json.loads(line)


class NamedPipeTransport:
    """One-request-per-connection NDJSON transport for DesktopLUT.

    On Windows, named pipes can be opened through the normal file API when the
    server has created the pipe. The DesktopLUT-side server does not exist yet;
    this transport is the client contract DLC will use once it does.
    """

    def __init__(self, pipe_name: str = DEFAULT_PIPE_NAME, *, timeout_s: float = 75.0) -> None:
        self.pipe_name = pipe_name
        self.timeout_s = float(timeout_s)

    def request(self, command: DesktopLutCommand) -> DesktopLutResponse:
        return _call_with_timeout(
            lambda: self._request_blocking(command),
            timeout_s=self.timeout_s,
            label=f"DesktopLUT API command {command.method!r}",
        )

    def _open_pipe(self) -> Any:
        busy_deadline = time.monotonic() + min(max(0.5, self.timeout_s), 15.0)
        not_found_retries = 0
        while True:
            if os.name == "nt":
                # Open via kernel32.CreateFileW so ctypes.get_last_error() yields real Win32 codes
                # (CPython's built-in open() goes through UCRT _wopen and never populates exc.winerror).
                handle = _KERNEL32.CreateFileW(
                    self.pipe_name,
                    _GENERIC_READ | _GENERIC_WRITE,
                    0,
                    None,
                    _OPEN_EXISTING,
                    0,
                    None,
                )
                if handle == _INVALID_HANDLE_VALUE or handle is None:
                    winerr = ctypes.get_last_error()
                    if winerr == 231:  # ERROR_PIPE_BUSY
                        rem_ms = int((busy_deadline - time.monotonic()) * 1000)
                        if rem_ms <= 0:
                            raise ctypes.WinError(winerr)
                        wait_ms = min(rem_ms, 2000)
                        if not _KERNEL32.WaitNamedPipeW(self.pipe_name, wait_ms):
                            time.sleep(min(0.05, wait_ms / 1000.0))
                        continue
                    if winerr == 2 and not_found_retries < 3:  # ERROR_FILE_NOT_FOUND (brief reconnect window)
                        not_found_retries += 1
                        time.sleep(0.05 * not_found_retries)
                        continue
                    raise ctypes.WinError(winerr)
                try:
                    fd = msvcrt.open_osfhandle(handle, os.O_RDWR | os.O_BINARY)
                except Exception:
                    _KERNEL32.CloseHandle(handle)
                    raise
                try:
                    return os.fdopen(fd, "r+b", buffering=0)
                except Exception:
                    os.close(fd)
                    raise
            else:
                return open(self.pipe_name, "r+b", buffering=0)

    def _request_blocking(self, command: DesktopLutCommand) -> DesktopLutResponse:
        payload = command.encode()
        with self._open_pipe() as pipe:
            view = memoryview(payload)
            while len(view) > 0:
                written = pipe.write(view)
                if not written:
                    raise DesktopLutApiError("DesktopLUT API pipe closed during write")
                view = view[written:]
            chunks: list[bytes] = []
            total = 0
            while True:
                chunk = pipe.read(4096)
                if not chunk:
                    break
                nl = chunk.find(b"\n")
                if nl != -1:
                    chunk = chunk[: nl + 1]
                    total += len(chunk)
                    if total > MAX_RESPONSE_BYTES:
                        raise DesktopLutApiError(
                            f"DesktopLUT API response exceeded {MAX_RESPONSE_BYTES} byte cap"
                        )
                    chunks.append(chunk)
                    break
                total += len(chunk)
                if total > MAX_RESPONSE_BYTES:
                    raise DesktopLutApiError(
                        f"DesktopLUT API response exceeded {MAX_RESPONSE_BYTES} byte cap"
                    )
                chunks.append(chunk)
        raw = b"".join(chunks)
        if not raw:
            raise DesktopLutApiError("DesktopLUT API returned an empty response")
        return DesktopLutResponse.from_dict(decode_message(raw))


def _call_with_timeout(fn: Callable[[], DesktopLutResponse], *, timeout_s: float,
                       label: str) -> DesktopLutResponse:
    """Run blocking pipe IO behind a bounded wait so the calibrator never wedges forever.

    On timeout the worker thread is ORPHANED, not killed: Windows file IO on the pipe has
    no portable cancel, so the daemon thread stays blocked in ``open``/``readline`` until
    the server responds or the process exits. Two consequences callers must own (fable
    Phase 9): (1) the request may still be APPLIED server-side after the client gave up —
    every ``mhc.set_*``/``apply``/``set_3dlut`` is idempotent so a retry is safe, but
    ``calibration.enter`` is NOT (a second enter overwrites the C++ restore snapshot with
    the already-cleared state; see the API spec's timeout_and_retries note); (2) the C++
    pipe is single-instance, so until the orphan's connection completes a retry fails fast
    with a pipe-busy ``OSError`` rather than reaching the server.
    """
    q: queue.Queue[tuple[bool, DesktopLutResponse | BaseException]] = queue.Queue(maxsize=1)

    def worker() -> None:
        try:
            q.put((True, fn()))
        except BaseException as exc:  # noqa: BLE001 - propagate transport failures unchanged
            q.put((False, exc))

    thread = threading.Thread(target=worker, name=f"desktoplut-pipe-request ({label})", daemon=True)
    thread.start()
    try:
        ok, value = q.get(timeout=max(0.001, timeout_s))
    except queue.Empty as exc:
        raise DesktopLutApiError(f"{label} timed out after {timeout_s:g}s") from exc
    if ok:
        return value  # type: ignore[return-value]
    raise value


class JsonlFileTransport:
    """Append-only file transport useful for contract diagnostics.

    It records requests as NDJSON and returns a synthetic success response. The
    real simulator lives in `desktoplut_mock.py`; this transport is intentionally
    dumb and file-based.
    """

    def __init__(self, path: Path) -> None:
        self.path = path

    def request(self, command: DesktopLutCommand) -> DesktopLutResponse:
        self.path.parent.mkdir(parents=True, exist_ok=True)
        with self.path.open("ab") as handle:
            handle.write(command.encode())
        return DesktopLutResponse(ok=True, result={"recorded": str(self.path), "method": command.method})


class DesktopLutClient:
    """Client for DesktopLUT's calibration control API."""

    def __init__(self, pipe_name: str = DEFAULT_PIPE_NAME, transport: DesktopLutTransport | None = None,
                 timeout_s: float = 75.0) -> None:
        self.pipe_name = pipe_name
        self.transport = transport or NamedPipeTransport(pipe_name, timeout_s=timeout_s)

    def send(self, command: DesktopLutCommand, *, raise_on_error: bool = True) -> DesktopLutResponse:
        response = self.transport.request(command)
        if raise_on_error and not response.ok:
            raise DesktopLutApiError(response.error or f"DesktopLUT API command failed: {command.method}")
        return response

    def call(self, method: str, params: dict[str, Any] | None = None) -> DesktopLutResponse:
        return self.send(DesktopLutCommand(method, params))

    def state_get(self) -> DesktopLutCommand:
        return DesktopLutCommand("state.get")

    def disable_all(self) -> DesktopLutCommand:
        return DesktopLutCommand("corrections.disable_all")

    def enter_calibration_mode(
        self,
        monitor: int,
        mode: str,
        dummy_icc_path: str,
        reason: str = "DesktopLUT Calibrator run",
    ) -> DesktopLutCommand:
        return DesktopLutCommand(
            "calibration.enter",
            {
                "monitor": monitor,
                "mode": mode,
                "dummy_icc_path": dummy_icc_path,
                "reason": reason,
            },
        )

    def calibration_status(self) -> DesktopLutCommand:
        return DesktopLutCommand("calibration.status")

    def exit_calibration_mode(self, restore_snapshot: bool = False) -> DesktopLutCommand:
        return DesktopLutCommand("calibration.exit", {"restore_snapshot": restore_snapshot})

    def set_mhc_base_grayscale(
        self, monitor: int, mode: str, point_count: int, points: list[float], deviations: dict[str, list[float]]
    ) -> DesktopLutCommand:
        return DesktopLutCommand(
            "mhc.set_base_grayscale",
            {"monitor": monitor, "mode": mode, "point_count": point_count, "points": points, "deviations": deviations},
        )

    def set_mhc_correction_grayscale(
        self, monitor: int, mode: str, point_count: int, points: list[float], deviations: dict[str, list[float]]
    ) -> DesktopLutCommand:
        return DesktopLutCommand(
            "mhc.set_correction_grayscale",
            {"monitor": monitor, "mode": mode, "point_count": point_count, "points": points, "deviations": deviations},
        )

    def set_mhc_primaries(self, monitor: int, mode: str, primaries: dict[str, float]) -> DesktopLutCommand:
        return DesktopLutCommand(
            "mhc.set_primaries",
            {"monitor": monitor, "mode": mode, "primaries": primaries},
        )

    def set_mhc_white(self, monitor: int, mode: str, x: float, y: float) -> DesktopLutCommand:
        return DesktopLutCommand(
            "mhc.set_white",
            {"monitor": monitor, "mode": mode, "x": x, "y": y},
        )

    def apply_mhc(self, monitor: int, mode: str) -> DesktopLutCommand:
        return DesktopLutCommand("mhc.apply", {"monitor": monitor, "mode": mode})

    def remove_mhc(self, monitor: int, mode: str) -> DesktopLutCommand:
        return DesktopLutCommand("mhc.remove", {"monitor": monitor, "mode": mode})

    def set_3dlut(self, monitor: int, mode: str, cube_path: str) -> DesktopLutCommand:
        return DesktopLutCommand(
            "runtime.set_3dlut",
            {"monitor": monitor, "mode": mode, "cube_path": cube_path},
        )

    def clear_3dlut(self, monitor: int, mode: str) -> DesktopLutCommand:
        return DesktopLutCommand("runtime.clear_3dlut", {"monitor": monitor, "mode": mode})

    def set_grayscale_tweak(self, monitor: int, mode: str, grayscale_tweak: dict[str, Any]) -> DesktopLutCommand:
        return DesktopLutCommand(
            "runtime.set_grayscale_tweak",
            {"monitor": monitor, "mode": mode, "grayscale_tweak": grayscale_tweak},
        )

    def disable_grayscale_tweak(self, monitor: int, mode: str) -> DesktopLutCommand:
        return DesktopLutCommand("runtime.disable_grayscale_tweak", {"monitor": monitor, "mode": mode})

    def verify_mhc(self, monitor: int, mode: str) -> DesktopLutCommand:
        return DesktopLutCommand("maintenance.verify_mhc", {"monitor": monitor, "mode": mode})

    def windows_query_profiles(self, monitor: int | None = None) -> DesktopLutCommand:
        params = {"monitor": monitor} if monitor is not None else {}
        return DesktopLutCommand("windows.query_profiles", params)

    def windows_query_gamma_ramp(self, monitor: int | None = None) -> DesktopLutCommand:
        params = {"monitor": monitor} if monitor is not None else {}
        return DesktopLutCommand("windows.query_gamma_ramp", params)

    def windows_query_monitors(self) -> DesktopLutCommand:
        return DesktopLutCommand("windows.query_monitors")
