"""A colorimeter correction built from the run's own native patches.

Argyll ``ccxxmake`` normally shows its own test window and walks the operator through both
instruments in one interactive session. That window is an SDR desktop window: it cannot show HDR
(PQ) patches, it is not the window the run measures in (on an emissive panel the window size
decides how hard the power limiter dims the picture), and the session lives outside the run's
records. ``ccxxmake -f ref.ti3,targ.ti3`` builds the same correction from two measurement files
instead. This module makes those files with the run's own stack:

1. the run's patch generator shows white, red, green and blue at the mode's own signal (HDR
   patches are HDR patches, in the run's window);
2. the spectrometer reads each (``spotread -O patch.sp`` gives XYZ and the spectrum): the
   **reference** file;
3. the operator swaps instruments; the colorimeter reads the same patches RAW (no correction, its
   ``-y`` display type): the **target** file;
4. ``ccxxmake -f`` computes the CCMX (reference + target), or the CCSS (``-S``, the reference's
   spectra alone: no colorimeter needed, and the file serves any colorimeter on this display).

Everything that touches hardware is a seam (a :data:`~dlc.measure_loop.MeasureFn` per instrument,
a runner for ``ccxxmake``), so the whole path runs offline against synthetic instruments. The file
layout follows Argyll's ``.ti3`` format description (``doc/File_Formats.html``) and the keyword set
of the corrections ``ccxxmake`` itself writes (``DISPLAY_TYPE_BASE_ID``, ``DISPLAY_TYPE_REFRESH``,
the instrument names).

Not validated on hardware yet: the first real build should be compared against a ``ccxxmake``
window build of the same display (:func:`compare_ccmx`).
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
from dataclasses import asdict, dataclass, field
from datetime import datetime
from pathlib import Path
from typing import Any, Callable, Mapping, Optional, Sequence

from .engine.patches import Transfer, to_signal
from .measure_loop import MeasureFn, MeasurePatch, Reading

__all__ = ["NativeRead", "Spectrum", "CaptureError", "native_patches", "capture", "ti3_text", "write_ti3",
           "read_ti3", "ccxxmake_argv", "run_ccxxmake", "build_in", "build_correction", "instrument_agreement",
           "read_ccmx", "compare_ccmx", "base_display_id", "resolve_base_id", "display_refresh", "file_sha256",
           "PATCH_ORDER", "DEFAULT_SIGNAL", "WHITE_LABEL",
           "NativeBuild", "NativeProbeSeams", "live_seams", "record_correction_file"]

# White first, then the primaries: the order of Argyll's own ``ref/ccxx.ti1``.
PATCH_ORDER: tuple[tuple[str, tuple[int, int, int]], ...] = (
    ("white", (1, 1, 1)), ("red", (1, 0, 0)), ("green", (0, 1, 0)), ("blue", (0, 0, 1)))
# The label of the white patch (:func:`native_patches`): its spectrum is the display's white SPD.
WHITE_LABEL = "probe-white"

# The signal the patches are shown at, per mode: the levels of the lab's RGBW set (dlc.dogegen:
# 242 of 255 in SDR, 712 of 1023 in HDR, about 600 nits of PQ). A correction is a match of spectra:
# the level only has to be the same for both instruments and bright enough for the spectrometer.
DEFAULT_SIGNAL: dict[str, float] = {"SDR": 242.0 / 255.0, "HDR": 712.0 / 1023.0}

# The colorimeter's base calibration a correction sits on, by Argyll display type (``-y``). The
# i1 DisplayPro's two generic types; anything else must be given (``base_display_id``'s default
# refuses to guess). The corrections ccxxmake wrote on this rig carry "1" for ``-y n``.
_BASE_ID_BY_TYPE: dict[str, int] = {"n": 1, "l": 1, "r": 2, "c": 2}
_REFRESH_TYPES = frozenset({"r", "c"})
_NON_REFRESH_TYPES = frozenset({"n", "l"})
# The base calibration an instrument reads with when no ``-y`` type is given: Argyll's
# doc/instruments.html marks the non-refresh type "[Default, CB1]" for the i1 DisplayPro (and
# for the Spyders and the DTP94).
_DEFAULT_BASE_ID = 1
# ccxxmake's display technology ids (``-t``) that name a refresh display: CRT, plasma, OLED,
# WOLED, DLP (doc/ccxxmake.html; "typically only LCD displays have a non-refresh nature"). The ids
# are case-sensitive. Three letters stand for two technologies each in that list (a = LCD White LED
# TFT / AMOLED, h = LCD RG Phosphor / DLP with an RGB wheel, i = LCD GB-R Phosphor / DLP with an
# RGBW wheel): nothing is concluded from those, nor from "u" (unknown). Every other id is an LCD.
_REFRESH_TECHS = frozenset({"c", "m", "o", "w", "p"})
_UNDECIDED_TECHS = frozenset({"", "u", "a", "h", "i"})
# What ccxxmake prints when it could not write its result. It still EXITS WITH 0 then (Argyll
# 3.3.0), so the exit code alone says nothing about the file.
_WRITE_FAILED = re.compile(r"Writing\s+CC(?:MX|SS)\s+file\b.*\bfailed with\b[^\r\n]*", re.IGNORECASE)
_BUILT_STEM = "probe_match_built"


class CaptureError(RuntimeError):
    """A patch could not be read (after the retry): nothing is written, nothing is built."""


@dataclass(frozen=True)
class Spectrum:
    """One emission spectrum on an evenly spaced wavelength axis."""

    start_nm: float
    end_nm: float
    values: tuple[float, ...]

    @property
    def bands(self) -> int:
        return len(self.values)

    def wavelengths(self) -> list[float]:
        n = self.bands
        if n < 2:
            return [self.start_nm] * n
        step = (self.end_nm - self.start_nm) / (n - 1)
        return [self.start_nm + i * step for i in range(n)]

    @classmethod
    def from_sp(cls, path: Path | str) -> "Spectrum":
        """Parse an Argyll ``.sp`` file (what ``spotread -O`` writes): ``SPECTRAL_BANDS`` /
        ``SPECTRAL_START_NM`` / ``SPECTRAL_END_NM`` and the one data row. The values are divided
        by ``SPECTRAL_NORM`` when the file carries one other than 1."""
        keys: dict[str, str] = {}
        row: Optional[list[float]] = None
        in_data = False
        for raw in Path(path).read_text(encoding="utf-8", errors="replace").splitlines():
            line = raw.strip()
            if not line or line.startswith("#"):
                continue
            if line == "BEGIN_DATA":
                in_data = True
                continue
            if line == "END_DATA":
                in_data = False
                continue
            if in_data:
                if row is None:
                    row = [float(tok) for tok in line.split()]
                continue
            parts = line.split(None, 1)
            if len(parts) == 2:
                keys[parts[0]] = parts[1].strip().strip('"')
        try:
            bands = int(float(keys["SPECTRAL_BANDS"]))
            start, end = float(keys["SPECTRAL_START_NM"]), float(keys["SPECTRAL_END_NM"])
        except (KeyError, ValueError) as exc:
            raise ValueError(f"{path}: not an Argyll spectrum file ({exc})") from exc
        if row is None or len(row) < bands:
            raise ValueError(f"{path}: {bands} spectral bands declared, {0 if row is None else len(row)} found")
        norm = float(keys.get("SPECTRAL_NORM") or 1.0) or 1.0
        return cls(start_nm=start, end_nm=end, values=tuple(v / norm for v in row[-bands:]))


@dataclass(frozen=True)
class NativeRead:
    """One patch as one instrument saw it. ``device_pct`` is the patch in percent of the code
    range (the ``.ti3`` device value); ``xyz`` is absolute (cd/m²)."""

    label: str
    rgb: tuple[int, int, int]
    device_pct: tuple[float, float, float]
    xyz: tuple[float, float, float]
    spectrum: Optional[Spectrum] = None
    reads: int = 1


def native_patches(transfer: Transfer, mode: str, *, signal: Optional[float] = None) -> list[MeasurePatch]:
    """White, red, green and blue at ``signal`` (a fraction of the code range; the mode's default
    when None), as patches of the run's own transfer and bit depth."""
    level = DEFAULT_SIGNAL["HDR" if str(mode).upper() == "HDR" else "SDR"] if signal is None else float(signal)
    if not 0.0 < level <= 1.0:
        raise ValueError(f"probe-match signal must be in (0, 1], got {level!r}")
    code = int(round(level * transfer.max_cv))
    out: list[MeasurePatch] = []
    for name, mask in PATCH_ORDER:
        rgb = (code * mask[0], code * mask[1], code * mask[2])
        out.append(MeasurePatch(label=f"probe-{name}", rgb=rgb, signal=to_signal([rgb], transfer)[0],
                                role="measurement", bit_depth=transfer.bit_depth))
    return out


def _spectrum_of(reading: Reading) -> Optional[Spectrum]:
    raw = reading.raw if isinstance(reading.raw, Mapping) else {}
    given = raw.get("spectrum")
    if isinstance(given, Spectrum):
        return given
    if isinstance(given, Mapping):
        return Spectrum(start_nm=float(given["start_nm"]), end_nm=float(given["end_nm"]),
                        values=tuple(float(v) for v in given["values"]))
    file = raw.get("spectral_file")
    if file and Path(str(file)).exists():
        return Spectrum.from_sp(str(file))
    return None


def capture(measure: MeasureFn, patches: Sequence[MeasurePatch], *, max_cv: int, need_spectrum: bool = False,
            reads: int = 1, retries: int = 1,
            on_read: Optional[Callable[[MeasurePatch, Reading], None]] = None) -> list[NativeRead]:
    """Read every patch through ``measure`` (which presents it and reads one instrument).
    ``reads`` > 1 averages XYZ (and the spectra, band by band). A read that fails is retried
    ``retries`` times; a patch that still cannot be read, or one without a spectrum when
    ``need_spectrum``, raises :class:`CaptureError` naming it."""
    out: list[NativeRead] = []
    for patch in patches:
        xyzs: list[tuple[float, float, float]] = []
        spectra: list[Spectrum] = []
        for _ in range(max(1, int(reads))):
            reading = measure(patch)
            attempt = 0
            while (not reading.ok or reading.xyz is None) and attempt < retries:
                attempt += 1
                reading = measure(patch)
            if on_read is not None:
                on_read(patch, reading)
            if not reading.ok or reading.xyz is None:
                raise CaptureError(f"{patch.label} {list(patch.rgb)} could not be read: "
                                   f"{reading.error or 'no reading'}")
            if reading.xyz[1] <= 0.0:
                raise CaptureError(f"{patch.label} {list(patch.rgb)} read no light "
                                   f"(Y = {reading.xyz[1]:g}): is the instrument on the patch?")
            xyzs.append(tuple(float(v) for v in reading.xyz))  # type: ignore[arg-type]
            spec = _spectrum_of(reading)
            if spec is not None:
                spectra.append(spec)
        if need_spectrum and len(spectra) != len(xyzs):
            raise CaptureError(f"{patch.label}: the reference read carries no spectrum "
                               "(a spectrometer and `spotread -O <file>.sp` are needed)")
        n = len(xyzs)
        xyz = (sum(v[0] for v in xyzs) / n, sum(v[1] for v in xyzs) / n, sum(v[2] for v in xyzs) / n)
        spectrum: Optional[Spectrum] = None
        if spectra:
            first = spectra[0]
            if any((s.bands, s.start_nm, s.end_nm) != (first.bands, first.start_nm, first.end_nm) for s in spectra):
                raise CaptureError(f"{patch.label}: the spectra of its reads are on different wavelength axes")
            spectrum = Spectrum(first.start_nm, first.end_nm,
                                tuple(sum(s.values[i] for s in spectra) / len(spectra) for i in range(first.bands)))
        out.append(NativeRead(label=patch.label, rgb=tuple(int(c) for c in patch.rgb),  # type: ignore[arg-type]
                              device_pct=tuple(100.0 * c / max_cv for c in patch.rgb),  # type: ignore[arg-type]
                              xyz=xyz, spectrum=spectrum, reads=n))
    return out


def base_display_id(display_type: Optional[str], given: Optional[int] = None) -> Optional[int]:
    """The ``DISPLAY_TYPE_BASE_ID`` of a colorimeter file: ``given`` when stated, else the i1
    DisplayPro's id for the generic types (``n``/``l`` = 1, ``r``/``c`` = 2), else None: not known
    from the type alone (:func:`resolve_base_id` is what a CCMX build asks)."""
    if given is not None:
        return int(given)
    return _BASE_ID_BY_TYPE.get(str(display_type or "").strip().lower()[:1])


def display_refresh(display_type: Optional[str] = None, display_tech: Optional[str] = None,
                    known: Optional[bool] = None) -> Optional[bool]:
    """Whether the display is one a colorimeter reads in refresh mode, or None when nothing says.

    The colorimeter's stated ``-y`` type decides when it is a generic one (``r``/``c`` refresh,
    ``n``/``l`` not): it is how the runs read this display. Otherwise what the caller ``known``s
    about the panel (an emissive panel is a refresh one), then ccxxmake's technology id ``-t``."""
    kind = str(display_type or "").strip().lower()[:1]
    if kind in _REFRESH_TYPES:
        return True
    if kind in _NON_REFRESH_TYPES:
        return False
    if known is not None:
        return bool(known)
    tech = str(display_tech or "").strip()
    if tech in _REFRESH_TECHS:
        return True
    if tech in _UNDECIDED_TECHS:
        return None
    return False


def resolve_base_id(display_type: Optional[str], given: Optional[int] = None, *,
                    display_tech: Optional[str] = None, display_refresh_known: Optional[bool] = None) -> int:
    """The ``DISPLAY_TYPE_BASE_ID`` a CCMX's colorimeter file MUST carry: ``ccxxmake -f`` ends with
    "The calibration base display mode not specified" without it (Argyll 3.3.0). It names the base
    calibration the colorimeter's reads were taken with, so it is never made up:

    * ``given`` (the profile's ``quirks.probe_match_base_id``) when stated;
    * the generic types' id (``n``/``l`` = 1, ``r``/``c`` = 2) for a stated ``-y`` type;
    * no ``-y`` type on a display known not to be a refresh one: the instrument's default
      calibration, 1 (the reads were taken without ``-y``).

    Everything else raises ``ValueError`` naming the profile field to set: a ``-y`` type whose base
    is not known, no type on a refresh display (the reads would be taken in the non-refresh mode
    and the correction would say so on a display that needs the other), no type on a display whose
    technology says nothing."""
    by_type = base_display_id(display_type, given)
    if by_type is not None:
        return by_type
    stated = str(display_type or "").strip()
    if stated:
        raise ValueError(
            f"the colorimeter's base calibration for display type -y {stated!r} is not known (only "
            "n / l = 1 and r / c = 2 are): a CCMX cannot be built without it. Set "
            "quirks.probe_match_base_id for this display in the profile (the CB number `spotread -?` "
            f"lists beside the type {stated!r} is built on).")
    refresh = display_refresh(None, display_tech, display_refresh_known)
    if refresh is False:
        return _DEFAULT_BASE_ID
    if refresh:
        raise ValueError(
            "this display is a refresh-type one (an emissive panel, a CRT, a plasma, a projector) and "
            "probe_match.colorimeter_display_type is not set: the colorimeter would be read in its "
            "non-refresh mode and the CCMX would carry that base. Set probe_match.colorimeter_display_type: "
            "r for this display in the profile.")
    raise ValueError(
        "probe_match.colorimeter_display_type is not set and probe_match.display_tech "
        f"({str(display_tech or '')!r}) does not say whether this is a refresh display: a CCMX needs the "
        "colorimeter's base calibration (DISPLAY_TYPE_BASE_ID). Set probe_match.colorimeter_display_type "
        "for this display in the profile (n = non-refresh, an LCD; r = refresh, an OLED / CRT / plasma).")


def _fmt(v: float) -> str:
    return f"{v:.6f}"


def ti3_text(reads: Sequence[NativeRead], *, instrument: str, spectral: bool, display_type: Optional[str] = None,
             base_id: Optional[int] = None, descriptor: str = "DLC native probe-match patches",
             created: Optional[str] = None, refresh: Optional[bool] = None) -> str:
    """The ``.ti3`` of one instrument's reads. Device values in percent, XYZ absolute
    (``NORMALIZED_TO_Y_100 "NO"``, with the white's ``LUMINANCE_XYZ_CDM2``). ``spectral`` marks
    the instrument (``INSTRUMENT_TYPE_SPECTRAL``) and adds the ``SPEC_nnn`` fields: every read
    must then carry a spectrum on one wavelength axis.

    ``DISPLAY_TYPE_REFRESH`` is ``refresh`` when given, else what ``display_type`` says. It matters
    in the REFERENCE file too: ccxxmake copies it into a ``.ccss``, and ``spotread -X file.ccss``
    then sets the colorimeter's refresh mode from the file, after and over its ``-y``."""
    if not reads:
        raise ValueError("a .ti3 needs at least one patch")
    spec0: Optional[Spectrum] = None
    if spectral:
        spec0 = reads[0].spectrum
        if spec0 is None or any(r.spectrum is None for r in reads):
            raise ValueError("a spectral .ti3 needs a spectrum for every patch")
        if any((r.spectrum.bands, r.spectrum.start_nm, r.spectrum.end_nm)  # type: ignore[union-attr]
               != (spec0.bands, spec0.start_nm, spec0.end_nm) for r in reads):
            raise ValueError("the patches' spectra are on different wavelength axes")
    white = max(reads, key=lambda r: r.xyz[1])
    if refresh is None:
        refresh = str(display_type or "").strip().lower()[:1] in _REFRESH_TYPES
    created = created or datetime.now().strftime("%a %b %d %H:%M:%S %Y")

    def kw(name: str, value: str, *, standard: bool = False) -> list[str]:
        return ([] if standard else [f'KEYWORD "{name}"']) + [f'{name} "{value}"']

    lines = ["CTI3   ", ""]
    lines += kw("DESCRIPTOR", descriptor, standard=True)
    lines += kw("ORIGINATOR", "DesktopLUT Calibrator (dlc.probe_match_native)", standard=True)
    lines += kw("CREATED", created, standard=True)
    lines += kw("DEVICE_CLASS", "DISPLAY")
    lines += kw("COLOR_REP", "RGB_XYZ")
    lines += kw("TARGET_INSTRUMENT", instrument)
    lines += kw("INSTRUMENT_TYPE_SPECTRAL", "YES" if spectral else "NO")
    lines += kw("DISPLAY_TYPE_REFRESH", "YES" if refresh else "NO")
    if not spectral and base_id is not None:
        lines += kw("DISPLAY_TYPE_BASE_ID", str(int(base_id)))
    lines += kw("NORMALIZED_TO_Y_100", "NO")
    lines += kw("LUMINANCE_XYZ_CDM2", " ".join(_fmt(v) for v in white.xyz))
    fields = ["SAMPLE_ID", "RGB_R", "RGB_G", "RGB_B", "XYZ_X", "XYZ_Y", "XYZ_Z"]
    if spec0 is not None:
        lines += kw("SPECTRAL_BANDS", str(spec0.bands))
        lines += kw("SPECTRAL_START_NM", _fmt(spec0.start_nm))
        lines += kw("SPECTRAL_END_NM", _fmt(spec0.end_nm))
        fields += [f"SPEC_{int(round(w))}" for w in spec0.wavelengths()]
    lines += ["", f"NUMBER_OF_FIELDS {len(fields)}", "BEGIN_DATA_FORMAT", " ".join(fields) + " ",
              "END_DATA_FORMAT", "", f"NUMBER_OF_SETS {len(reads)}", "BEGIN_DATA"]
    for i, r in enumerate(reads, start=1):
        row = [str(i)] + [f"{v:.4f}" for v in r.device_pct] + [_fmt(v) for v in r.xyz]
        if spec0 is not None:
            row += [_fmt(v) for v in r.spectrum.values]  # type: ignore[union-attr]
        lines.append(" ".join(row) + " ")
    lines += ["END_DATA", ""]
    return "\n".join(lines)


def write_ti3(path: Path | str, reads: Sequence[NativeRead], **kw: Any) -> Path:
    p = Path(path)
    p.parent.mkdir(parents=True, exist_ok=True)
    p.write_text(ti3_text(reads, **kw), encoding="utf-8", newline="\n")
    return p


def read_ti3(path: Path | str) -> dict[str, Any]:
    """Parse a ``.ti3`` back: ``{"keywords": {...}, "fields": [...], "rows": [[...], ...]}`` (the
    rows as strings). Enough to check a file before it is handed to ``ccxxmake``."""
    keywords: dict[str, str] = {}
    fields: list[str] = []
    rows: list[list[str]] = []
    section = None
    for raw in Path(path).read_text(encoding="utf-8", errors="replace").splitlines():
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        if line in ("BEGIN_DATA_FORMAT", "BEGIN_DATA"):
            section = line
            continue
        if line in ("END_DATA_FORMAT", "END_DATA"):
            section = None
            continue
        if section == "BEGIN_DATA_FORMAT":
            fields += line.split()
        elif section == "BEGIN_DATA":
            rows.append(line.split())
        else:
            parts = line.split(None, 1)
            if len(parts) == 2 and parts[0] != "KEYWORD":
                keywords[parts[0]] = parts[1].strip().strip('"')
    return {"keywords": keywords, "fields": fields, "rows": rows}


def ccxxmake_argv(ccxxmake: Path | str, *, kind: str, reference_ti3: Path | str, output: Path | str,
                  target_ti3: Optional[Path | str] = None, display_tech: str = "u",
                  display_name: Optional[str] = None, description: Optional[str] = None,
                  observer: Optional[str] = None) -> list[str]:
    """``ccxxmake -f``: a CCMX from the reference and the target file, or (``kind="ccss"``) a CCSS
    from the reference's spectra alone. No window, no instrument: a pure computation."""
    kind = str(kind).lower()
    if kind not in ("ccmx", "ccss"):
        raise ValueError(f"correction kind must be ccmx or ccss, got {kind!r}")
    if kind == "ccmx" and target_ti3 is None:
        raise ValueError("a CCMX needs the colorimeter's target .ti3 as well as the reference")
    argv = [str(ccxxmake), "-v", "-t", str(display_tech)]
    if kind == "ccss":
        argv.append("-S")
    files = str(reference_ti3) if kind == "ccss" else f"{reference_ti3},{target_ti3}"
    argv += ["-f", files]
    if observer:
        argv += ["-o", str(observer)]
    if display_name:
        argv += ["-I", str(display_name)]
    if description:
        argv += ["-E", str(description)]
    argv.append(str(output))
    return argv


def run_ccxxmake(argv: Sequence[str], *, cwd: Optional[Path | str] = None, timeout: float = 300.0,
                 runner: Optional[Callable[..., Any]] = None) -> dict[str, Any]:
    """Run ``ccxxmake -f`` hidden (no console window, below-normal priority, no stdin) and return
    ``{"returncode", "stdout", "stderr", "error"}``. Never raises for a failed or missing tool."""
    run = runner or subprocess.run
    flags = (getattr(subprocess, "CREATE_NO_WINDOW", 0) | getattr(subprocess, "BELOW_NORMAL_PRIORITY_CLASS", 0)
             if os.name == "nt" else 0)
    try:
        done = run([str(a) for a in argv], cwd=str(cwd) if cwd else None, text=True, capture_output=True,
                   stdin=subprocess.DEVNULL, timeout=timeout, check=False, creationflags=flags)
    except subprocess.TimeoutExpired:
        return {"returncode": None, "stdout": "", "stderr": "", "error": f"ccxxmake timed out after {timeout:g} s"}
    except OSError as exc:
        return {"returncode": None, "stdout": "", "stderr": "", "error": f"{type(exc).__name__}: {exc}"}
    return {"returncode": done.returncode, "stdout": done.stdout or "", "stderr": done.stderr or "",
            "error": None if done.returncode == 0 else f"ccxxmake exited with {done.returncode}"}


def build_in(work_dir: Path | str, *, ccxxmake: Path | str, kind: str, reference_name: str,
             target_name: Optional[str] = None, output: Path | str, runner: Optional[Callable[..., Any]] = None,
             **argv_kw: Any) -> tuple[list[str], dict[str, Any], Optional[str]]:
    """Run ``ccxxmake -f`` inside ``work_dir`` on the ``.ti3`` files there and put what it built at
    ``output``. Returns ``(argv, run result, error)``; ``error`` None means ``output`` IS this
    build's file.

    Two properties of ``ccxxmake`` (Argyll 3.3.0) shape this:

    * it splits the ``-f`` argument at every comma, so a path with a comma in it is read as two
      files: the files are named relative to ``work_dir`` (the working directory), never by path;
    * it exits with 0 when it could not WRITE its result (it only prints "Writing CCMX file ...
      failed with ..."), so an earlier correction still lying at ``output`` would pass for the new
      one. It therefore writes a fresh file in ``work_dir`` (any old one is removed first), that
      file must exist, be non-empty and not be disowned by such a line, and only then is it copied
      beside ``output`` and moved onto it in one step. A failed build leaves ``output`` untouched.
    """
    work, output = Path(work_dir), Path(output)
    kind = str(kind).lower()
    for name in (reference_name, target_name):
        if name and ("," in name or Path(name).name != name):
            raise ValueError(f"{name!r}: ccxxmake -f takes plain file names in its working directory")
    built = work / f"{_BUILT_STEM}.{kind}"
    argv = ccxxmake_argv(ccxxmake, kind=kind, reference_ti3=reference_name, target_ti3=target_name,
                         output=built.name, **argv_kw)
    try:
        built.unlink(missing_ok=True)
    except OSError as exc:
        return argv, {"returncode": None, "stdout": "", "stderr": "", "error": None}, (
            f"an earlier build's {built} could not be removed ({exc}): nothing was built")
    done = run_ccxxmake(argv, cwd=work, runner=runner)
    error = done.get("error")
    if error is None:
        said = _WRITE_FAILED.search((done.get("stdout") or "") + "\n" + (done.get("stderr") or ""))
        if said:
            error = f"ccxxmake could not write the correction (it exits with 0 all the same): {said.group(0).strip()}"
        elif not built.exists() or built.stat().st_size == 0:
            error = f"ccxxmake reported success but wrote no correction at {built}"
    if error is None:
        staged = output.with_name(f".{output.name}.{os.getpid()}.tmp")
        try:
            output.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(built, staged)
            os.replace(staged, output)
        except OSError as exc:
            error = f"the correction was built ({built}) but could not be put at {output}: {exc}"
            try:
                staged.unlink(missing_ok=True)
            except OSError:
                pass
    return argv, done, error


def _xy(xyz: Sequence[float]) -> tuple[float, float]:
    s = float(sum(xyz))
    return (xyz[0] / s, xyz[1] / s) if s > 0 else (0.0, 0.0)


def instrument_agreement(reference: Sequence[NativeRead], target: Sequence[NativeRead]) -> dict[str, Any]:
    """How the two instruments saw the same patches, before any correction: per patch the
    chromaticity difference and the luminance ratio (colorimeter / spectrometer). Evidence for
    whoever judges the build: the ratio is about the same on every patch when both instruments
    sat on the same spot (``luminance_ratio_spread`` is max / min of it), and a colorimeter that
    was moved off the patch or onto another window shows as one patch far from the rest."""
    by_label = {r.label: r for r in target}
    rows: list[dict[str, Any]] = []
    ratios: list[float] = []
    for ref in reference:
        tgt = by_label.get(ref.label)
        if tgt is None:
            continue
        (rx, ry), (tx, ty) = _xy(ref.xyz), _xy(tgt.xyz)
        ratio = tgt.xyz[1] / ref.xyz[1] if ref.xyz[1] > 0 else None
        if ratio:
            ratios.append(ratio)
        rows.append({"patch": ref.label, "reference_xy": [round(rx, 5), round(ry, 5)],
                     "target_xy": [round(tx, 5), round(ty, 5)],
                     "dxy": round(((tx - rx) ** 2 + (ty - ry) ** 2) ** 0.5, 5),
                     "reference_nits": round(ref.xyz[1], 4), "target_nits": round(tgt.xyz[1], 4),
                     "luminance_ratio": round(ratio, 5) if ratio else None})
    spread = (max(ratios) / min(ratios)) if ratios and min(ratios) > 0 else None
    return {"patches": rows, "matched": len(rows),
            "luminance_ratio_spread": round(spread, 4) if spread else None}


def read_ccmx(path: Path | str) -> Optional[list[list[float]]]:
    """The 3×3 matrix of a ``.ccmx`` (rows of XYZ_X XYZ_Y XYZ_Z), or None when the file holds none
    (a CCSS, an unreadable file)."""
    try:
        parsed = read_ti3(path)
        rows = [[float(v) for v in row[-3:]] for row in parsed["rows"]]
    except (OSError, ValueError):
        return None
    return rows if len(rows) == 3 and all(len(r) == 3 for r in rows) else None


def compare_ccmx(a: Path | str, b: Path | str) -> Optional[dict[str, Any]]:
    """The largest and the mean absolute difference between two corrections' matrices: the check
    a first native build owes against a ``ccxxmake`` window build of the same display."""
    ma, mb = read_ccmx(a), read_ccmx(b)
    if ma is None or mb is None:
        return None
    diffs = [abs(ma[i][j] - mb[i][j]) for i in range(3) for j in range(3)]
    return {"max_abs": round(max(diffs), 6), "mean_abs": round(sum(diffs) / 9.0, 6)}


def file_sha256(path: Path | str) -> Optional[str]:
    try:
        return hashlib.sha256(Path(path).read_bytes()).hexdigest()
    except OSError:
        return None


@dataclass
class NativeBuild:
    """What one native correction build did (``as_dict`` is the stage digest's evidence)."""

    kind: str
    output: str
    reference_ti3: str
    target_ti3: Optional[str]
    argv: list[str]
    ok: bool
    error: Optional[str] = None
    returncode: Optional[int] = None
    sha256: Optional[str] = None
    agreement: Optional[dict[str, Any]] = None
    log: Optional[str] = None
    notes: list[str] = field(default_factory=list)
    cwd: Optional[str] = None                 # the directory ``argv`` ran in (its file names are relative to it)
    refresh: Optional[bool] = None            # the DISPLAY_TYPE_REFRESH the files say
    base_id: Optional[int] = None             # the DISPLAY_TYPE_BASE_ID of the colorimeter's file (CCMX)

    def as_dict(self) -> dict[str, Any]:
        return asdict(self)


def build_correction(*, ccxxmake: Path | str, kind: str, out_dir: Path | str, output: Path | str,
                     reference: Sequence[NativeRead], target: Optional[Sequence[NativeRead]] = None,
                     reference_instrument: str, target_instrument: Optional[str] = None,
                     colorimeter_display_type: Optional[str] = None, colorimeter_base_id: Optional[int] = None,
                     display_tech: str = "u", display_name: Optional[str] = None,
                     description: Optional[str] = None, observer: Optional[str] = None,
                     runner: Optional[Callable[..., Any]] = None, created: Optional[str] = None,
                     display_refresh_known: Optional[bool] = None) -> NativeBuild:
    """Write the ``.ti3`` file(s) into ``out_dir`` and run ``ccxxmake -f`` there
    (:func:`build_in`: a fresh file, checked, then moved onto ``output``; a build that fails leaves
    whatever was at ``output`` alone). A CCSS needs only the reference (with spectra); a CCMX needs
    both, and the colorimeter's base calibration (:func:`resolve_base_id`; a build without one is
    not attempted and says which profile field to set). Both files carry the same
    ``DISPLAY_TYPE_REFRESH`` (:func:`display_refresh`; ``display_refresh_known`` is what the caller
    knows about the panel, True for an emissive one). Nothing is recorded anywhere (the caller
    ingests a build that is ``ok``)."""
    kind = str(kind).lower()
    out_dir, output = Path(out_dir), Path(output)
    refresh = bool(display_refresh(colorimeter_display_type, display_tech, display_refresh_known))
    ref_path = write_ti3(out_dir / "probe_match_reference.ti3", reference, instrument=reference_instrument,
                         spectral=(kind == "ccss" or all(r.spectrum is not None for r in reference)),
                         descriptor="DLC native probe-match patches: reference instrument", created=created,
                         refresh=refresh)
    tgt_path: Optional[Path] = None
    notes: list[str] = []
    agreement = None
    base_id: Optional[int] = None
    if kind == "ccmx":
        if not target:
            raise ValueError("a CCMX needs the colorimeter's reads as well as the reference's")
        try:
            base_id = resolve_base_id(colorimeter_display_type, colorimeter_base_id, display_tech=display_tech,
                                      display_refresh_known=display_refresh_known)
        except ValueError as exc:
            return NativeBuild(kind=kind, output=str(output), reference_ti3=str(ref_path), target_ti3=None,
                               argv=[], ok=False, error=str(exc), cwd=str(out_dir), refresh=refresh)
        if not str(colorimeter_display_type or "").strip() and colorimeter_base_id is None:
            notes.append("no colorimeter display type is stated: DISPLAY_TYPE_BASE_ID is the instrument's "
                         f"default calibration ({base_id}), which is what a read without -y uses")
        tgt_path = write_ti3(out_dir / "probe_match_target.ti3", target,
                             instrument=target_instrument or "colorimeter", spectral=False,
                             display_type=colorimeter_display_type, base_id=base_id,
                             descriptor="DLC native probe-match patches: colorimeter, uncorrected",
                             created=created, refresh=refresh)
        agreement = instrument_agreement(reference, target)
        if agreement["matched"] != len(reference) or len(target) != len(reference):
            raise ValueError("the reference and the target reads are not the same patches")
    argv, done, error = build_in(out_dir, ccxxmake=ccxxmake, kind=kind, reference_name=ref_path.name,
                                 target_name=tgt_path.name if tgt_path else None, output=output, runner=runner,
                                 display_tech=display_tech, display_name=display_name, description=description,
                                 observer=observer)
    log_path = out_dir / "probe_match_ccxxmake.log"
    try:
        log_path.write_text((done.get("stdout") or "") + "\n--- stderr ---\n" + (done.get("stderr") or ""),
                            encoding="utf-8")
    except OSError:
        pass
    return NativeBuild(kind=kind, output=str(output), reference_ti3=str(ref_path),
                       target_ti3=str(tgt_path) if tgt_path else None, argv=[str(a) for a in argv],
                       ok=error is None, error=error, returncode=done.get("returncode"),
                       sha256=file_sha256(output) if error is None else None, agreement=agreement,
                       log=str(log_path), notes=notes, cwd=str(out_dir), refresh=refresh, base_id=base_id)


# ---------------------------------------------------------------------------------------------
# the live seams (the only part that touches instruments; composed by the calibrate CLI)
# ---------------------------------------------------------------------------------------------

@dataclass
class NativeProbeSeams:
    """What ``Calibration.native_probe`` carries: one measure function per instrument (each
    presents the patch and reads it), their names for the files, and how ``ccxxmake -f`` is run
    (None = hidden subprocess)."""

    reference_measure: MeasureFn
    target_measure: Optional[MeasureFn] = None
    reference_instrument: str = "spectrometer"
    target_instrument: str = "colorimeter"
    runner: Optional[Callable[..., Any]] = None
    calibrate_hint: Optional[str] = None


def _one_shot_meter(*, presenter: Any, argyll: Any, planned_port: int, out_dir: Path, spectral: bool,
                    high_res: bool, display_type: Optional[str], skip_calibration: bool,
                    read_timeout: float) -> MeasureFn:
    """Present a patch and take ONE ``spotread`` reading of it (``-O <label>.sp`` when
    ``spectral``). The instrument's port is resolved at the first read (ports move when an
    instrument is plugged in between the two captures)."""
    from .argyll import SpotreadRequest, parse_xyz, parse_yxy
    from .measure_rgbw import resolve_spotread_instrument_port

    out_dir.mkdir(parents=True, exist_ok=True)
    state: dict[str, Any] = {}

    def measure(patch: MeasurePatch) -> Reading:
        if "port" not in state:
            port, evidence = resolve_spotread_instrument_port(argyll, int(planned_port))
            if not evidence.get("ok", True):
                return Reading(xyz=None, yxy=None, ok=False, error=str(evidence.get("reason")),
                               raw={"port_resolution": evidence})
            state["port"] = port
        presenter.show(patch)
        sp = (out_dir / f"{patch.label}.sp") if spectral else None
        request = SpotreadRequest(port=state["port"], output_sp=sp, high_res=high_res,
                                  display_type=display_type, skip_calibration=skip_calibration)
        try:
            done = argyll.run_spotread_once(request, timeout_seconds=int(read_timeout))
        except subprocess.TimeoutExpired:
            return Reading(xyz=None, yxy=None, ok=False,
                           error=f"spotread timed out after {read_timeout:.0f} s (waiting for a calibration?)",
                           raw={"timed_out": True})
        except OSError as exc:
            return Reading(xyz=None, yxy=None, ok=False, error=f"spotread could not start: {exc}", raw={})
        text = (done.stdout or "") + "\n" + (done.stderr or "")
        xyz, yxy = parse_xyz(text), parse_yxy(text)
        error = None
        if xyz is None:
            tail = " | ".join(ln.strip() for ln in text.splitlines() if ln.strip())[-300:]
            error = f"spotread gave no reading (exit {done.returncode}): {tail}"
        return Reading(xyz=xyz, yxy=yxy, ok=error is None, error=error,
                       raw={"returncode": done.returncode, "spectral_file": str(sp) if sp else None})

    return measure


def live_seams(*, presenter: Any, argyll: Any, spectro_port: int, colorimeter_port: int, out_dir: Path | str,
               kind: str = "ccmx", high_res: bool = False, colorimeter_display_type: Optional[str] = None,
               spectro_display_type: Optional[str] = None, reference_instrument: str = "spectrometer",
               target_instrument: str = "colorimeter", read_timeout: float = 120.0) -> NativeProbeSeams:
    """The seams for a real capture: the spectrometer read with its stored calibration
    (``spotread -N -O patch.sp``; the operator calibrates it once on its tile beforehand, the
    command is ``calibrate_hint``), the colorimeter read uncorrected in its display type."""
    out = Path(out_dir)
    reference = _one_shot_meter(presenter=presenter, argyll=argyll, planned_port=spectro_port,
                                out_dir=out / "reference", spectral=True, high_res=high_res,
                                display_type=spectro_display_type, skip_calibration=True,
                                read_timeout=read_timeout)
    target = None
    if str(kind).lower() != "ccss":
        # No -N here: the i1 DisplayPro refuses it, and its start-up calibration is instant.
        target = _one_shot_meter(presenter=presenter, argyll=argyll, planned_port=colorimeter_port,
                                 out_dir=out / "target", spectral=False, high_res=False,
                                 display_type=colorimeter_display_type, skip_calibration=False,
                                 read_timeout=read_timeout)
    hint = (f"{getattr(argyll, 'spotread', 'spotread')} -c {spectro_port} -e" + (" -H" if high_res else "")
            + "   (calibrate on the tile when it asks, take one reading, quit with q)")
    return NativeProbeSeams(reference_measure=reference, target_measure=target,
                            reference_instrument=reference_instrument, target_instrument=target_instrument,
                            calibrate_hint=hint)


# ---------------------------------------------------------------------------------------------
# a correction file somebody else made, recorded as THIS display's correction for one mode
# ---------------------------------------------------------------------------------------------

def record_correction_file(store: Any, *, display: str, mode: str, file: Path | str, made: Optional[str] = None,
                           reference_instrument: Optional[str] = None,
                           colorimeter_display_type: Optional[str] = None) -> Any:
    """Put ``file`` (a ``.ccss`` or ``.ccmx``) into ``display``'s ``mode`` slot of the correction
    store, with its kind and hash: the route for an owner without a spectrometer (a CCSS made for
    this panel type serves any colorimeter), and one slot per display and mode instead of one
    meter-wide file. The white recorded beside an earlier correction is kept. Raises ``ValueError``
    for a file that is missing, empty or neither kind."""
    from .correction_store import MODE_RECORDED, CorrectionRecord

    path = Path(file)
    kind = path.suffix.lower().lstrip(".")
    if kind not in ("ccss", "ccmx"):
        raise ValueError(f"{path.name}: a colorimeter correction is a .ccss or a .ccmx file")
    if not path.exists() or path.stat().st_size == 0:
        raise ValueError(f"{path}: no such correction file (or it is empty)")
    head = path.read_text(encoding="utf-8", errors="replace").lstrip()[:8].upper()
    if not head.startswith(kind.upper()):
        raise ValueError(f"{path.name}: the file does not start with the {kind.upper()} signature")
    today = made or datetime.now().date().isoformat()
    prior = store.get(display, mode)
    return store.record(CorrectionRecord(
        display=display, mode=mode, mode_source=MODE_RECORDED,
        correction_file=str(path.resolve()), correction_made=today,
        spd_file=(prior.spd_file if prior else None), white_xy=(prior.white_xy if prior else None),
        white_provenance=(prior.white_provenance if prior else None),
        observer=(prior.observer if prior else None), anchor=(prior.anchor if prior else None),
        strength=(prior.strength if prior else None), updated=datetime.now().date().isoformat(),
        correction_kind=kind, correction_sha256=file_sha256(path),
        reference_instrument=reference_instrument, colorimeter_display_type=colorimeter_display_type,
        capture="recorded-file"))


# ---------------------------------------------------------------------------------------------
# command line: the offline halves (build from existing files, compare two corrections, record)
# ---------------------------------------------------------------------------------------------

def main(argv: Optional[Sequence[str]] = None) -> int:
    ap = argparse.ArgumentParser(
        prog="python -m dlc.probe_match_native",
        description="Colorimeter corrections from native-patch measurement files (no instrument is "
                    "touched here; the capture itself is `dlc.calibrate --flow build-correction "
                    "--probe-capture native`).")
    sub = ap.add_subparsers(dest="cmd", required=True)
    b = sub.add_parser("build", help="run ccxxmake -f on existing .ti3 files")
    b.add_argument("--ccxxmake", required=True)
    b.add_argument("--kind", choices=("ccmx", "ccss"), default="ccmx")
    b.add_argument("--reference", required=True, help="the spectrometer's .ti3")
    b.add_argument("--target", help="the colorimeter's .ti3 (CCMX only)")
    b.add_argument("--display-tech", default="u", help="ccxxmake -t technology id")
    b.add_argument("--display-name")
    b.add_argument("--description")
    b.add_argument("--observer")
    b.add_argument("--output", required=True)
    c = sub.add_parser("compare", help="the difference between two .ccmx matrices")
    c.add_argument("a")
    c.add_argument("b")
    r = sub.add_parser("record", help="record an existing .ccss / .ccmx as one display's correction for one mode")
    r.add_argument("--store", required=True, help="correction_store.json (beside the calibration profile)")
    r.add_argument("--display", required=True, help="the display's name, as in the profile")
    r.add_argument("--mode", required=True, choices=("SDR", "HDR"))
    r.add_argument("--file", required=True)
    r.add_argument("--reference-instrument", help="the instrument (or source) the file rests on")
    r.add_argument("--display-type", help="the Argyll -y type the colorimeter is read with")
    args = ap.parse_args(argv)
    if args.cmd == "record":
        from .correction_store import CorrectionStore

        store = CorrectionStore.load(args.store)
        if store.corrupt:
            print(json.dumps({"error": f"{args.store} exists but does not parse: not overwritten"}, indent=2))
            return 1
        try:
            rec = record_correction_file(store, display=args.display, mode=args.mode, file=args.file,
                                         reference_instrument=args.reference_instrument,
                                         colorimeter_display_type=args.display_type)
        except ValueError as exc:
            print(json.dumps({"error": str(exc)}, indent=2))
            return 1
        print(json.dumps({"recorded": rec.as_dict(), "store": str(store.path)}, indent=2))
        return 0
    if args.cmd == "compare":
        diff = compare_ccmx(args.a, args.b)
        print(json.dumps(diff if diff is not None else {"error": "one of the files holds no 3x3 matrix"}, indent=2))
        return 0 if diff is not None else 1
    if args.kind == "ccmx" and not args.target:
        print(json.dumps({"error": "a CCMX needs --target (the colorimeter's .ti3) as well as --reference"}, indent=2))
        return 1
    # The files are copied into a working directory of their own and named from there: ccxxmake
    # splits -f at every comma, and it writes a fresh file there (see build_in).
    with tempfile.TemporaryDirectory(prefix="dlc_probe_match_") as tmp:
        names: dict[str, Optional[str]] = {"reference": None, "target": None}
        try:
            for role, src in (("reference", args.reference), ("target", args.target if args.kind == "ccmx" else None)):
                if src:
                    names[role] = f"probe_match_{role}.ti3"
                    shutil.copyfile(src, Path(tmp) / names[role])
        except OSError as exc:
            print(json.dumps({"error": f"{type(exc).__name__}: {exc}"}, indent=2))
            return 1
        cmd, done, error = build_in(tmp, ccxxmake=args.ccxxmake, kind=args.kind, reference_name=names["reference"],
                                    target_name=names["target"], output=args.output,
                                    display_tech=args.display_tech, display_name=args.display_name,
                                    description=args.description, observer=args.observer)
    ok = error is None
    print(json.dumps({"argv": cmd, "ok": ok, "error": error, "output": args.output,
                      "sha256": file_sha256(args.output) if ok else None,
                      "stderr_tail": (done["stderr"] or "")[-600:]}, indent=2))
    return 0 if ok else 1


if __name__ == "__main__":  # pragma: no cover
    sys.exit(main())
