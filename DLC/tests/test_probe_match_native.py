"""A colorimeter correction from the run's own native patches (``dlc.probe_match_native``), and the
colorimeter-only route beside it. Everything runs offline: the spectrometer and the colorimeter are
synthetic (the colorimeter is the truth seen through a known 3x3 error), and ``ccxxmake -f`` is a
stand-in that reads the two ``.ti3`` files this code wrote and solves the matrix from them. The
matrix it finds being the inverse of the colorimeter's error is the proof that the files carry the
right numbers for the right patches.
"""

from __future__ import annotations

import datetime
import json
import subprocess
from dataclasses import replace
from pathlib import Path
from types import SimpleNamespace

import numpy as np
import pytest

from dlc import calibration_profile as cp
from dlc import probe_match_native as pmn
from dlc.calibrate import (NATIVE_PROBE_RATIO_SPREAD, AdjudicationRequired, Calibration, Decision,
                           MappingAdjudicator, _auto_on_live_measuring_run, meter_display_type_for)
from dlc.controller import CalibrationController
from dlc.correction_store import CorrectionRecord, CorrectionStore
from dlc.engine.patches import Transfer
from dlc.measure_loop import Reading, SyntheticPanel
from dlc.runs import create_run, open_run

SDR = Transfer.power(gamma=2.2, peak_nits=120.0, bit_depth=10)
PQ = Transfer.pq(bit_depth=10)
# What the uncorrected colorimeter does to the truth (a few percent, off-diagonal terms included).
# The colorimeter's error. Its luminance row is sized like a real one: the corrections of five
# real displays imply a colorimeter/spectrometer luminance ratio that differs between white, red,
# green and blue by 1.01-1.04 (LCD) and up to 1.18 (WOLED); this one gives about 1.06.
ERROR = np.array([[1.04, 0.02, -0.01], [0.01, 0.97, 0.004], [-0.02, 0.01, 1.08]])
BANDS = 36


def _spectrum_for(xyz) -> dict:
    # a made-up emission spectrum that depends on the patch (so a file mix-up would show)
    values = [round(0.001 * (1 + i) * (xyz[0] + 2 * xyz[1] + 3 * xyz[2]) / 600.0, 6) for i in range(BANDS)]
    return {"start_nm": 380.0, "end_nm": 730.0, "values": values}


def _instruments(transfer=SDR):
    panel = SyntheticPanel(transfer=transfer, start_temp=1.0, cold_blue_gain=1.0)
    log = {"reference": [], "target": []}

    def spectrometer(patch):
        log["reference"].append(tuple(patch.rgb))
        r = panel(patch)
        return Reading(xyz=r.xyz, yxy=r.yxy, ok=True, raw={"spectrum": _spectrum_for(r.xyz)})

    def colorimeter(patch):
        log["target"].append(tuple(patch.rgb))
        xyz = tuple(float(v) for v in ERROR @ np.array(panel(patch).xyz))
        return Reading(xyz=xyz, yxy=None, ok=True)

    return spectrometer, colorimeter, log


def fake_ccxxmake(argv, **kw):
    """Stands in for ``ccxxmake -f``: reads the files named on the command line and writes the
    correction they determine (a least-squares 3x3 for a CCMX, the spectra for a CCSS). It keeps
    the real tool's contract (Argyll 3.3.0): relative names are resolved in the working directory,
    the ``-f`` argument is split at EVERY comma, a colorimeter file without
    ``DISPLAY_TYPE_BASE_ID`` ends the run, and the reference's ``DISPLAY_TYPE_REFRESH`` goes into
    the result."""
    assert kw.get("stdin") is subprocess.DEVNULL and kw.get("capture_output") is True
    cwd = Path(kw.get("cwd") or ".")
    names = argv[argv.index("-f") + 1].split(",")
    if len(names) != (1 if "-S" in argv else 2):
        return SimpleNamespace(returncode=1, stdout="", stderr=f"ccxxmake: -f names {len(names)} files: {names}")
    files = [cwd / n for n in names]
    out = cwd / argv[-1]
    ref = pmn.read_ti3(files[0])
    assert ref["keywords"]["INSTRUMENT_TYPE_SPECTRAL"] == "YES"
    refresh = ref["keywords"]["DISPLAY_TYPE_REFRESH"]

    def xyz_of(parsed):
        i = parsed["fields"].index("XYZ_X")
        return np.array([[float(v) for v in row[i:i + 3]] for row in parsed["rows"]]).T

    if "-S" in argv:
        assert ref["keywords"]["SPECTRAL_BANDS"] == str(BANDS)
        out.write_text(f'CCSS   \n\nDISPLAY_TYPE_REFRESH "{refresh}"\nSPECTRAL_BANDS "{BANDS}"\n', encoding="utf-8")
    else:
        tgt = pmn.read_ti3(files[1])
        assert tgt["keywords"]["INSTRUMENT_TYPE_SPECTRAL"] == "NO"
        base = tgt["keywords"].get("DISPLAY_TYPE_BASE_ID")
        if not base or int(base) == 0:
            return SimpleNamespace(returncode=1, stdout="", stderr=(
                f"ccxxmake: Error - The calibration base display mode not specified in the '{names[1]}' file"))
        matrix = xyz_of(ref) @ np.linalg.pinv(xyz_of(tgt))
        rows = "\n".join(" ".join(f"{v:.6f}" for v in row) for row in matrix)
        out.write_text(f'CCMX   \n\nDISPLAY_TYPE_BASE_ID "{base}"\nDISPLAY_TYPE_REFRESH "{refresh}"\n\n'
                       "NUMBER_OF_FIELDS 3\nBEGIN_DATA_FORMAT\nXYZ_X XYZ_Y XYZ_Z \nEND_DATA_FORMAT\n\n"
                       f"NUMBER_OF_SETS 3\nBEGIN_DATA\n{rows}\nEND_DATA\n", encoding="utf-8")
    return SimpleNamespace(returncode=0, stdout="ok", stderr="")


# ---------------------------------------------------------------------------------------------
# the patches and the files
# ---------------------------------------------------------------------------------------------

def test_the_patches_are_white_red_green_blue_at_the_modes_own_signal():
    hdr = pmn.native_patches(PQ, "HDR")
    assert [p.label for p in hdr] == ["probe-white", "probe-red", "probe-green", "probe-blue"]
    assert [p.rgb for p in hdr] == [(712, 712, 712), (712, 0, 0), (0, 712, 0), (0, 0, 712)]
    assert hdr[0].signal[0] == pytest.approx(712 / 1023) and hdr[0].bit_depth == 10
    sdr8 = pmn.native_patches(Transfer.power(gamma=2.2, peak_nits=120.0, bit_depth=8), "SDR")
    assert sdr8[0].rgb == (242, 242, 242)                       # the lab's RGBW level
    assert pmn.native_patches(SDR, "SDR", signal=1.0)[1].rgb == (1023, 0, 0)
    with pytest.raises(ValueError):
        pmn.native_patches(SDR, "SDR", signal=0.0)


def test_the_reference_file_is_a_spectral_ti3_and_the_target_file_names_its_display_type(tmp_path: Path):
    spectrometer, colorimeter, _ = _instruments()
    patches = pmn.native_patches(SDR, "SDR")
    ref = pmn.capture(spectrometer, patches, max_cv=SDR.max_cv, need_spectrum=True)
    tgt = pmn.capture(colorimeter, patches, max_cv=SDR.max_cv)
    ref_file = pmn.write_ti3(tmp_path / "ref.ti3", ref, instrument="X-Rite ColorMunki", spectral=True)
    tgt_file = pmn.write_ti3(tmp_path / "tgt.ti3", tgt, instrument="X-Rite i1 DisplayPro, ColorMunki Display",
                             spectral=False, display_type="n", base_id=pmn.base_display_id("n"))
    text = ref_file.read_text(encoding="utf-8")
    assert text.startswith("CTI3") and 'KEYWORD "DEVICE_CLASS"\nDEVICE_CLASS "DISPLAY"' in text
    r = pmn.read_ti3(ref_file)
    assert r["keywords"]["COLOR_REP"] == "RGB_XYZ" and r["keywords"]["NORMALIZED_TO_Y_100"] == "NO"
    assert r["keywords"]["INSTRUMENT_TYPE_SPECTRAL"] == "YES" and r["keywords"]["TARGET_INSTRUMENT"] == "X-Rite ColorMunki"
    assert (r["keywords"]["SPECTRAL_BANDS"], r["keywords"]["SPECTRAL_START_NM"]) == ("36", "380.000000")
    assert r["fields"][:7] == ["SAMPLE_ID", "RGB_R", "RGB_G", "RGB_B", "XYZ_X", "XYZ_Y", "XYZ_Z"]
    assert r["fields"][7] == "SPEC_380" and r["fields"][-1] == "SPEC_730" and len(r["fields"]) == 7 + BANDS
    assert len(r["rows"]) == 4 and all(len(row) == 7 + BANDS for row in r["rows"])
    # device values in percent of the code range, XYZ absolute, the white's luminance in the header
    assert [float(v) for v in r["rows"][1][1:4]] == pytest.approx([100.0 * 971 / 1023, 0.0, 0.0], abs=1e-3)
    assert float(r["rows"][0][5]) == pytest.approx(ref[0].xyz[1], abs=1e-5)
    assert float(r["keywords"]["LUMINANCE_XYZ_CDM2"].split()[1]) == pytest.approx(ref[0].xyz[1], abs=1e-5)
    t = pmn.read_ti3(tgt_file)
    assert t["keywords"]["INSTRUMENT_TYPE_SPECTRAL"] == "NO" and t["keywords"]["DISPLAY_TYPE_REFRESH"] == "NO"
    assert t["keywords"]["DISPLAY_TYPE_BASE_ID"] == "1" and "SPECTRAL_BANDS" not in t["keywords"]
    assert len(t["fields"]) == 7
    # a refresh-type colorimeter file says so; an unknown type's base id is not known from the type
    refresh = pmn.ti3_text(tgt, instrument="c", spectral=False, display_type="r", base_id=pmn.base_display_id("r"))
    assert 'DISPLAY_TYPE_REFRESH "YES"' in refresh and 'DISPLAY_TYPE_BASE_ID "2"' in refresh
    assert pmn.base_display_id("x") is None and pmn.base_display_id("x", 7) == 7
    # the refresh keyword can be stated outright (a reference file has no display type of its own)
    assert 'DISPLAY_TYPE_REFRESH "YES"' in pmn.ti3_text(ref, instrument="s", spectral=True, refresh=True)
    assert 'DISPLAY_TYPE_REFRESH "NO"' in pmn.ti3_text(tgt, instrument="c", spectral=False, display_type="r",
                                                       refresh=False)
    with pytest.raises(ValueError, match="spectrum for every patch"):
        pmn.ti3_text(tgt, instrument="s", spectral=True)


def test_a_spotread_spectrum_file_is_read_with_its_scale(tmp_path: Path):
    sp = tmp_path / "white.sp"
    sp.write_text('SPECT   \n\nDESCRIPTOR "Argyll Spectral power/reflectance information"\n'
                  'MEAS_TYPE "EMISSION"\nSPECTRAL_BANDS "4"\nSPECTRAL_START_NM "380.000000"\n'
                  'SPECTRAL_END_NM "410.000000"\nSPECTRAL_NORM "2.000000"\n\nNUMBER_OF_FIELDS 4\n'
                  'BEGIN_DATA_FORMAT\nSPEC_380 SPEC_390 SPEC_400 SPEC_410 \nEND_DATA_FORMAT\n\n'
                  'NUMBER_OF_SETS 1\nBEGIN_DATA\n0.2 0.4 0.6 0.8 \nEND_DATA\n', encoding="utf-8")
    spec = pmn.Spectrum.from_sp(sp)
    assert (spec.bands, spec.start_nm, spec.end_nm) == (4, 380.0, 410.0)
    assert spec.values == pytest.approx((0.1, 0.2, 0.3, 0.4)) and spec.wavelengths() == [380.0, 390.0, 400.0, 410.0]
    # a read that names the file (what the live spectrometer seam returns) is picked up from it
    reads = pmn.capture(lambda p: Reading(xyz=(90.0, 100.0, 110.0), yxy=None, ok=True, raw={"spectral_file": str(sp)}),
                        pmn.native_patches(SDR, "SDR")[:1], max_cv=SDR.max_cv, need_spectrum=True)
    assert reads[0].spectrum == spec
    (tmp_path / "bad.sp").write_text("not a spectrum\n", encoding="utf-8")
    with pytest.raises(ValueError, match="not an Argyll spectrum file"):
        pmn.Spectrum.from_sp(tmp_path / "bad.sp")


def test_a_patch_that_cannot_be_read_stops_the_capture_and_names_itself():
    patches = pmn.native_patches(SDR, "SDR")
    calls = {"n": 0}

    def flaky(patch):                                            # the first read of every patch fails
        calls["n"] += 1
        if calls["n"] % 2 == 1:
            return Reading(xyz=None, yxy=None, ok=False, error="glitch")
        return Reading(xyz=(50.0, 60.0, 70.0), yxy=None, ok=True)

    assert len(pmn.capture(flaky, patches, max_cv=SDR.max_cv)) == 4      # one retry each: fine
    with pytest.raises(pmn.CaptureError, match="probe-white .* could not be read: no instrument"):
        pmn.capture(lambda p: Reading(xyz=None, yxy=None, ok=False, error="no instrument"), patches, max_cv=SDR.max_cv)
    with pytest.raises(pmn.CaptureError, match="read no light"):
        pmn.capture(lambda p: Reading(xyz=(0.0, 0.0, 0.0), yxy=None, ok=True), patches, max_cv=SDR.max_cv)
    with pytest.raises(pmn.CaptureError, match="carries no spectrum"):
        pmn.capture(lambda p: Reading(xyz=(1.0, 1.0, 1.0), yxy=None, ok=True), patches, max_cv=SDR.max_cv,
                    need_spectrum=True)
    # several reads of a patch are averaged
    seq = iter([(10.0, 10.0, 10.0), (12.0, 14.0, 16.0)])
    avg = pmn.capture(lambda p: Reading(xyz=next(seq), yxy=None, ok=True), patches[:1], max_cv=SDR.max_cv, reads=2)
    assert avg[0].xyz == pytest.approx((11.0, 12.0, 13.0)) and avg[0].reads == 2


def test_the_ccxxmake_command_is_file_mode_only():
    ccmx = pmn.ccxxmake_argv("ccxxmake.exe", kind="ccmx", reference_ti3="r.ti3", target_ti3="t.ti3",
                             output="o.ccmx", display_tech="s", display_name="Panel", description="d")
    assert ccmx == ["ccxxmake.exe", "-v", "-t", "s", "-f", "r.ti3,t.ti3", "-I", "Panel", "-E", "d", "o.ccmx"]
    ccss = pmn.ccxxmake_argv("ccxxmake.exe", kind="ccss", reference_ti3="r.ti3", output="o.ccss", observer="1931_2")
    assert ccss == ["ccxxmake.exe", "-v", "-t", "u", "-S", "-f", "r.ti3", "-o", "1931_2", "o.ccss"]
    for flag in ("-d", "-P", "-F", "-y", "-C"):                  # no window, no instrument, no settle command
        assert flag not in ccmx and flag not in ccss
    with pytest.raises(ValueError, match="needs the colorimeter's target"):
        pmn.ccxxmake_argv("c", kind="ccmx", reference_ti3="r.ti3", output="o.ccmx")
    with pytest.raises(ValueError):
        pmn.ccxxmake_argv("c", kind="icc", reference_ti3="r.ti3", output="o")


def test_ccxxmake_is_run_hidden_and_a_missing_tool_is_an_answer_not_a_crash(tmp_path: Path):
    seen = {}

    def runner(argv, **kw):
        seen.update(kw, argv=argv)
        return SimpleNamespace(returncode=3, stdout="", stderr="bad file")

    done = pmn.run_ccxxmake(["ccxxmake.exe", "-f", "a,b", "o"], runner=runner)
    assert done["error"] == "ccxxmake exited with 3" and done["stderr"] == "bad file"
    assert seen["stdin"] is subprocess.DEVNULL and seen["check"] is False
    if hasattr(subprocess, "CREATE_NO_WINDOW"):
        assert seen["creationflags"] & subprocess.CREATE_NO_WINDOW
        assert seen["creationflags"] & subprocess.BELOW_NORMAL_PRIORITY_CLASS
    missing = pmn.run_ccxxmake([str(tmp_path / "no_such_ccxxmake.exe"), "-f", "a,b", "o"])
    assert missing["returncode"] is None and missing["error"]


def test_the_built_matrix_undoes_the_colorimeters_error(tmp_path: Path):
    spectrometer, colorimeter, _ = _instruments(PQ)
    patches = pmn.native_patches(PQ, "HDR")
    ref = pmn.capture(spectrometer, patches, max_cv=PQ.max_cv)
    tgt = pmn.capture(colorimeter, patches, max_cv=PQ.max_cv)
    built = pmn.build_correction(ccxxmake="ccxxmake.exe", kind="ccmx", out_dir=tmp_path / "pm",
                                 output=tmp_path / "out" / "panel_HDR.ccmx", reference=ref, target=tgt,
                                 reference_instrument="spectro", target_instrument="i1", colorimeter_display_type="n",
                                 display_tech="s", display_name="Panel", runner=fake_ccxxmake)
    assert built.ok and built.sha256 == pmn.file_sha256(built.output) and Path(built.log).exists()
    # the files are named relative to the directory ccxxmake runs in, and it writes a fresh file there
    assert built.argv[built.argv.index("-f") + 1] == "probe_match_reference.ti3,probe_match_target.ti3"
    assert built.cwd == str(tmp_path / "pm") and built.argv[-1] == "probe_match_built.ccmx"
    assert (Path(built.reference_ti3).parent, Path(built.target_ti3).parent) == (tmp_path / "pm", tmp_path / "pm")
    assert (tmp_path / "pm" / "probe_match_built.ccmx").read_bytes() == Path(built.output).read_bytes()
    assert (built.base_id, built.refresh) == (1, False)
    matrix = np.array(pmn.read_ccmx(built.output))
    assert matrix == pytest.approx(np.linalg.inv(ERROR), abs=2e-4)
    # the corrected colorimeter reads what the spectrometer read, on every patch
    for r, t in zip(ref, tgt):
        assert matrix @ np.array(t.xyz) == pytest.approx(np.array(r.xyz), rel=1e-3, abs=0.01)
    # the evidence beside it: how far apart the instruments were before the correction
    agreement = built.agreement
    assert agreement["matched"] == 4 and agreement["luminance_ratio_spread"] < NATIVE_PROBE_RATIO_SPREAD
    assert all(row["dxy"] > 0 for row in agreement["patches"])
    assert pmn.compare_ccmx(built.output, built.output) == {"max_abs": 0.0, "mean_abs": 0.0}
    # a build that ccxxmake refuses is reported, with the reads kept on disk
    refused = pmn.build_correction(ccxxmake="ccxxmake.exe", kind="ccmx", out_dir=tmp_path / "pm2",
                                   output=tmp_path / "out2" / "x.ccmx", reference=ref, target=tgt,
                                   reference_instrument="s", colorimeter_display_type="n",
                                   runner=lambda argv, **kw: SimpleNamespace(returncode=1, stdout="", stderr="no"))
    assert not refused.ok and "exited with 1" in refused.error and Path(refused.reference_ti3).exists()
    silent = pmn.build_correction(ccxxmake="ccxxmake.exe", kind="ccmx", out_dir=tmp_path / "pm3",
                                  output=tmp_path / "out3" / "x.ccmx", reference=ref, target=tgt,
                                  reference_instrument="s", colorimeter_display_type="n",
                                  runner=lambda argv, **kw: SimpleNamespace(returncode=0, stdout="", stderr=""))
    assert not silent.ok and "wrote no correction" in silent.error and not (tmp_path / "out3" / "x.ccmx").exists()


# ---------------------------------------------------------------------------------------------
# the ccxxmake -f contract (red-team 2026-12-15, from the disassembly of Argyll 3.3.0)
# ---------------------------------------------------------------------------------------------

def _reads(transfer=SDR, mode="SDR", *, spectra=False):
    spectrometer, colorimeter, _ = _instruments(transfer)
    patches = pmn.native_patches(transfer, mode)
    return (pmn.capture(spectrometer, patches, max_cv=transfer.max_cv, need_spectrum=spectra),
            pmn.capture(colorimeter, patches, max_cv=transfer.max_cv))


def _refresh_of(path) -> str:
    return pmn.read_ti3(path)["keywords"]["DISPLAY_TYPE_REFRESH"]


@pytest.mark.parametrize("kw, expected", [
    ({"display_tech": "o"}, "YES"),                                       # OLED
    ({"display_tech": "w"}, "YES"),                                       # WOLED
    ({"display_tech": "c"}, "YES"),                                       # CRT
    ({"display_tech": "s", "colorimeter_display_type": "r"}, "YES"),      # the colorimeter's stated type
    ({"display_tech": "u", "display_refresh_known": True}, "YES"),        # the profile says the panel is emissive
    ({"display_tech": "s"}, "NO"),                                        # LCD PFS Phosphor IPS
    ({"display_tech": "u"}, "NO"),                                        # nothing says: as before
    ({"display_tech": "a"}, "NO"),                                        # one letter, two technologies: no guess
    ({"display_tech": "a", "display_refresh_known": True}, "YES"),
    ({"display_tech": "o", "colorimeter_display_type": "n"}, "NO"),       # the stated type is how runs read it
])
def test_a_ccss_carries_the_displays_refresh_mode(tmp_path: Path, kw, expected):
    """``ccxxmake -S -f`` copies ``DISPLAY_TYPE_REFRESH`` from the reference file into the ``.ccss``, and
    ``spotread -X`` sets the colorimeter's refresh mode from it AFTER ``-y``: a reference file that
    always said NO put every OLED read with a native CCSS back into the non-refresh mode."""
    ref, _ = _reads(spectra=True)
    built = pmn.build_correction(ccxxmake="ccxxmake.exe", kind="ccss", out_dir=tmp_path / "pm",
                                 output=tmp_path / "panel.ccss", reference=ref, reference_instrument="spectro",
                                 display_name="Panel", runner=fake_ccxxmake, **kw)
    assert built.ok and built.refresh is (expected == "YES")
    assert _refresh_of(built.reference_ti3) == expected
    assert f'DISPLAY_TYPE_REFRESH "{expected}"' in Path(built.output).read_text(encoding="utf-8")


def test_the_refresh_mode_and_the_base_id_of_a_display():
    assert pmn.display_refresh("r") is True and pmn.display_refresh("n", "o") is False
    assert pmn.display_refresh(None, "o") is True and pmn.display_refresh(None, "m") is True
    assert pmn.display_refresh(None, "s") is False and pmn.display_refresh(None, "L") is False
    for undecided in (None, "", "u", "a", "h", "i"):
        assert pmn.display_refresh(None, undecided) is None
        assert pmn.display_refresh(None, undecided, True) is True
    assert pmn.display_refresh("x", "o") is True                 # a type that says nothing: the technology
    assert pmn.display_refresh(None, "C") is False               # the ids are case-sensitive: "c" is the CRT
    # the base id a CCMX must carry
    assert pmn.resolve_base_id("n") == 1 and pmn.resolve_base_id("r", display_tech="s") == 2
    assert pmn.resolve_base_id("x", 7) == 7 and pmn.resolve_base_id(None, 3, display_tech="u") == 3
    assert pmn.resolve_base_id(None, display_tech="s") == 1      # no -y on an LCD: the instrument's default
    with pytest.raises(ValueError, match=r"quirks\.probe_match_base_id"):
        pmn.resolve_base_id("x")
    for tech in ("u", "", None, "a"):
        with pytest.raises(ValueError, match=r"probe_match\.colorimeter_display_type"):
            pmn.resolve_base_id(None, display_tech=tech)
    # a refresh display read without -y is read in the NON-refresh mode: not stamped 2, asked for
    for kw in ({"display_tech": "o"}, {"display_tech": "u", "display_refresh_known": True}):
        with pytest.raises(ValueError, match=r"probe_match\.colorimeter_display_type: r"):
            pmn.resolve_base_id(None, **kw)


def test_a_ccmx_is_never_handed_to_ccxxmake_without_the_colorimeters_base_id(tmp_path: Path):
    ref, tgt = _reads()
    calls: list[list[str]] = []

    def runner(argv, **kw):
        calls.append(list(argv))
        return fake_ccxxmake(argv, **kw)

    def build(name, **kw):
        return pmn.build_correction(ccxxmake="ccxxmake.exe", kind="ccmx", out_dir=tmp_path / name,
                                    output=tmp_path / name / "out.ccmx", reference=ref, target=tgt,
                                    reference_instrument="spectro", runner=runner, **kw)

    def base_of(built):
        return pmn.read_ti3(built.target_ti3)["keywords"].get("DISPLAY_TYPE_BASE_ID")

    # the stand-in refuses a file without the keyword, as ccxxmake does
    bare = tmp_path / "bare"
    pmn.write_ti3(bare / "r.ti3", ref, instrument="s", spectral=True)
    pmn.write_ti3(bare / "t.ti3", tgt, instrument="c", spectral=False)
    argv, _, error = pmn.build_in(bare, ccxxmake="ccxxmake.exe", kind="ccmx", reference_name="r.ti3",
                                  target_name="t.ti3", output=bare / "o.ccmx", runner=fake_ccxxmake)
    assert error and "exited with 1" in error and not (bare / "o.ccmx").exists()

    lcd = build("lcd", display_tech="s")                              # no -y on an LCD: the default, and it says so
    assert lcd.ok and lcd.base_id == 1 and base_of(lcd) == "1" and "default calibration (1)" in lcd.notes[0]
    oled = build("oled", display_tech="w", colorimeter_display_type="r")
    assert oled.ok and oled.base_id == 2 and base_of(oled) == "2" and not oled.notes
    assert _refresh_of(oled.reference_ti3) == _refresh_of(oled.target_ti3) == "YES"
    assert 'DISPLAY_TYPE_BASE_ID "2"' in Path(oled.output).read_text(encoding="utf-8")
    quirk = build("quirk", display_tech="s", colorimeter_display_type="x", colorimeter_base_id=5)
    assert quirk.ok and base_of(quirk) == "5"
    ran = len(calls)
    for name, kw, field in (("unknown", {}, "probe_match.colorimeter_display_type"),
                            ("oled_bare", {"display_tech": "o"}, "probe_match.colorimeter_display_type: r"),
                            ("emissive", {"display_refresh_known": True}, "probe_match.colorimeter_display_type: r"),
                            ("odd", {"colorimeter_display_type": "x"}, "quirks.probe_match_base_id")):
        built = build(name, **kw)
        assert not built.ok and field in built.error and built.target_ti3 is None and built.sha256 is None
        assert Path(built.reference_ti3).exists() and not (tmp_path / name / "out.ccmx").exists()
    assert len(calls) == ran                                          # ccxxmake was not run for any of them


def test_a_write_ccxxmake_failed_at_never_passes_for_a_build_over_an_earlier_file(tmp_path: Path):
    """ccxxmake exits with 0 when it cannot write its result. With an earlier correction still at the
    output path, "exit 0 and the file is there" took the OLD file for the new build."""
    ref, tgt = _reads()
    output = tmp_path / "argyll" / "Panel.ccmx"
    output.parent.mkdir()
    output.write_text("CCMX   \n\nan earlier build\n", encoding="utf-8")
    earlier = output.read_bytes()

    def write_fails(argv, **kw):
        return SimpleNamespace(returncode=0, stderr="", stdout=(
            f"Writing CCMX file '{argv[-1]}' failed with 'Unable to open file for writing'\n"))

    def writes_nothing(argv, **kw):
        return SimpleNamespace(returncode=0, stdout="", stderr="")

    def writes_then_disowns(argv, **kw):                               # a truncated file AND the message
        (Path(kw["cwd"]) / argv[-1]).write_text("CCMX   \n", encoding="utf-8")
        return SimpleNamespace(returncode=0, stdout="", stderr=(
            f"Writing CCMX file '{argv[-1]}' failed with 'disk full'"))

    for i, (runner, why) in enumerate(((write_fails, "could not write the correction"),
                                       (writes_nothing, "wrote no correction"),
                                       (writes_then_disowns, "disk full"))):
        built = pmn.build_correction(ccxxmake="ccxxmake.exe", kind="ccmx", out_dir=tmp_path / f"pm{i}",
                                     output=output, reference=ref, target=tgt, reference_instrument="spectro",
                                     colorimeter_display_type="n", runner=runner)
        assert not built.ok and why in built.error and built.sha256 is None and built.returncode == 0
        assert output.read_bytes() == earlier                          # the earlier correction is untouched
        assert not list(output.parent.glob("*.tmp"))

    # a leftover of an earlier build in the working directory is not this build's file either
    stale_dir = tmp_path / "pm_stale"
    stale_dir.mkdir()
    (stale_dir / "probe_match_built.ccmx").write_text("CCMX   \n\nleft behind\n", encoding="utf-8")
    left = pmn.build_correction(ccxxmake="ccxxmake.exe", kind="ccmx", out_dir=stale_dir, output=output,
                                reference=ref, target=tgt, reference_instrument="spectro",
                                colorimeter_display_type="n", runner=writes_nothing)
    assert not left.ok and "wrote no correction" in left.error and output.read_bytes() == earlier

    # and a build that works replaces it, whole
    good = pmn.build_correction(ccxxmake="ccxxmake.exe", kind="ccmx", out_dir=tmp_path / "pm_good", output=output,
                                reference=ref, target=tgt, reference_instrument="spectro",
                                colorimeter_display_type="n", runner=fake_ccxxmake)
    assert good.ok and output.read_bytes() != earlier and good.sha256 == pmn.file_sha256(output)
    assert np.array(pmn.read_ccmx(output)) == pytest.approx(np.linalg.inv(ERROR), abs=2e-4)
    assert not list(output.parent.glob("*.tmp"))


def test_a_comma_in_the_run_folder_does_not_split_the_file_list(tmp_path: Path):
    """ccxxmake splits ``-f`` at every comma: with full paths, a run folder named "a,b" made three
    files of two."""
    ref, tgt = _reads()
    out_dir = tmp_path / "runs, 2026" / "probe_match"
    built = pmn.build_correction(ccxxmake="ccxxmake.exe", kind="ccmx", out_dir=out_dir,
                                 output=tmp_path / "bin, x" / "Panel.ccmx", reference=ref, target=tgt,
                                 reference_instrument="spectro", colorimeter_display_type="n", runner=fake_ccxxmake)
    assert built.ok, built.error
    assert "," not in built.argv[-1] and built.argv[built.argv.index("-f") + 1].count(",") == 1
    assert np.array(pmn.read_ccmx(built.output)) == pytest.approx(np.linalg.inv(ERROR), abs=2e-4)
    # the stand-in splits like the tool: the same build by full path is what used to be sent, and fails
    by_path = fake_ccxxmake(["ccxxmake.exe", "-f", f"{built.reference_ti3},{built.target_ti3}",
                             str(tmp_path / "by_path.ccmx")],
                            stdin=subprocess.DEVNULL, capture_output=True, cwd=str(out_dir))
    assert by_path.returncode == 1 and "names 4 files" in by_path.stderr
    with pytest.raises(ValueError, match="plain file names"):
        pmn.build_in(out_dir, ccxxmake="c", kind="ccss", reference_name="a,b.ti3", output=tmp_path / "o.ccss")
    with pytest.raises(ValueError, match="plain file names"):
        pmn.build_in(out_dir, ccxxmake="c", kind="ccss", reference_name=str(out_dir / "r.ti3"),
                     output=tmp_path / "o.ccss")


def test_the_command_line_build_keeps_the_same_contract(tmp_path: Path, monkeypatch, capsys):
    ref, tgt = _reads()
    src = tmp_path / "files, kept"
    ref_file = pmn.write_ti3(src / "my reference.ti3", ref, instrument="spectro", spectral=True)
    tgt_file = pmn.write_ti3(src / "my,target.ti3", tgt, instrument="i1", spectral=False, display_type="n", base_id=1)
    output = tmp_path / "out" / "Panel.ccmx"
    output.parent.mkdir()
    output.write_text("CCMX   \n\nan earlier build\n", encoding="utf-8")
    earlier = output.read_bytes()
    args = ["build", "--ccxxmake", "ccxxmake.exe", "--kind", "ccmx", "--reference", str(ref_file),
            "--target", str(tgt_file), "--display-tech", "s", "--output", str(output)]

    monkeypatch.setattr(pmn.subprocess, "run", lambda argv, **kw: SimpleNamespace(
        returncode=0, stdout="Writing CCMX file 'x' failed with 'no'", stderr=""))
    assert pmn.main(args) == 1
    said = json.loads(capsys.readouterr().out)
    assert said["ok"] is False and "could not write" in said["error"] and output.read_bytes() == earlier

    monkeypatch.setattr(pmn.subprocess, "run", fake_ccxxmake)
    assert pmn.main(args) == 0
    said = json.loads(capsys.readouterr().out)
    assert said["ok"] is True and said["sha256"] == pmn.file_sha256(output) and output.read_bytes() != earlier
    assert said["argv"][said["argv"].index("-f") + 1] == "probe_match_reference.ti3,probe_match_target.ti3"
    assert pmn.main(["build", "--ccxxmake", "c", "--reference", str(ref_file), "--output", str(output)]) == 1
    assert "--target" in json.loads(capsys.readouterr().out)["error"]


def test_a_ccss_needs_the_spectrometer_alone(tmp_path: Path):
    spectrometer, _, _ = _instruments()
    ref = pmn.capture(spectrometer, pmn.native_patches(SDR, "SDR"), max_cv=SDR.max_cv, need_spectrum=True)
    built = pmn.build_correction(ccxxmake="ccxxmake.exe", kind="ccss", out_dir=tmp_path / "pm",
                                 output=tmp_path / "panel.ccss", reference=ref, reference_instrument="spectro",
                                 display_tech="o", display_name="OLED", runner=fake_ccxxmake)
    assert built.ok and built.target_ti3 is None and "-S" in built.argv and built.agreement is None
    assert Path(built.output).read_text(encoding="utf-8").startswith("CCSS")


def test_an_instrument_off_the_patch_shows_in_the_luminance_ratios():
    spectrometer, colorimeter, _ = _instruments()
    patches = pmn.native_patches(SDR, "SDR")
    ref = pmn.capture(spectrometer, patches, max_cv=SDR.max_cv)

    def slipped(patch):                                          # half off the window from green on
        r = colorimeter(patch)
        k = 0.5 if patch.label in ("probe-green", "probe-blue") else 1.0
        return Reading(xyz=tuple(v * k for v in r.xyz), yxy=None, ok=True)

    off = pmn.instrument_agreement(ref, pmn.capture(slipped, patches, max_cv=SDR.max_cv))
    assert off["luminance_ratio_spread"] > NATIVE_PROBE_RATIO_SPREAD


# ---------------------------------------------------------------------------------------------
# the stage: reference capture, swap, target capture, build, ingest
# ---------------------------------------------------------------------------------------------

def _calibration(tmp_path: Path, name: str, decisions: dict, *, mode: str = "SDR", tech: str | None = None,
                 kind: str = "ccmx", native: bool = True, transfer=SDR, patch_scale=None, probe: dict | None = None):
    run_dir = tmp_path / name
    ctx = open_run(run_dir) if (run_dir / "manifest.json").exists() else create_run(mode, display="synthetic",
                                                                                 run_dir=run_dir)
    base = cp.Profile.synthetic(output_dir=str(tmp_path / "results"))
    display = base.displays[0]
    display = replace(display, panel=replace(display.panel, tech=tech or display.panel.tech),
                      probe_match=replace(display.probe_match, kind=kind, patch_scale=patch_scale, **(probe or {})))
    calib = Calibration(ctx=ctx, profile=replace(base, displays=(display,)), monitor=0, mode=mode,
                        controller=CalibrationController.mock(),
                        measure=SyntheticPanel(transfer=transfer, start_temp=1.0, cold_blue_gain=1.0),
                        adjudicator=MappingAdjudicator({k: Decision(v) for k, v in decisions.items()}),
                        run_date=datetime.date(2026, 12, 15))
    spectrometer, colorimeter, log = _instruments(transfer)
    if native:
        calib.probe_capture = "native"
        calib.native_probe = pmn.NativeProbeSeams(
            reference_measure=spectrometer, target_measure=(None if kind == "ccss" else colorimeter),
            reference_instrument="X-Rite ColorMunki", target_instrument="X-Rite i1 DisplayPro", runner=fake_ccxxmake)
    return calib, log


def test_a_native_build_pauses_for_each_placement_and_never_rereads_an_instrument(tmp_path: Path):
    calib, log = _calibration(tmp_path, "native", {})
    with pytest.raises(AdjudicationRequired) as first:
        calib.run("build-correction")
    assert first.value.request.key == "probe-match:reference" and first.value.request.recommendation == "ready"
    assert log == {"reference": [], "target": []}                # nothing is read before someone says ready

    calib, log = _calibration(tmp_path, "native", {"probe-match:reference": "ready"})
    with pytest.raises(AdjudicationRequired) as swap:
        calib.run("build-correction")
    assert swap.value.request.key == "probe-match:swap"
    assert len(log["reference"]) == 4 and log["target"] == []    # the spectrometer's pass is done
    assert [p["label"] for p in swap.value.request.digest["reference"]["patches"]] == [
        "probe-white", "probe-red", "probe-green", "probe-blue"]

    calib, log = _calibration(tmp_path, "native", {"probe-match:reference": "ready", "probe-match:swap": "ready"})
    with pytest.raises(AdjudicationRequired) as build:
        calib.run("build-correction")
    assert build.value.request.key == "probe-match:build" and build.value.request.recommendation == "done"
    assert log["reference"] == [] and len(log["target"]) == 4    # the resumed run reads the colorimeter only
    digest = build.value.request.digest
    assert digest["capture"] == "native-patches" and digest["build"]["ok"] and digest["hardware_note"]
    assert calib._correction_store().get("Synthetic mini-LED", "SDR") is None        # nothing recorded yet
    assert not Path(calib._probe_match_commands()["ccmx_out"]).exists()              # durable path stays untouched until done

    calib, log = _calibration(tmp_path, "native", {"probe-match:reference": "ready", "probe-match:swap": "ready",
                                                   "probe-match:build": "done"})
    result = calib.run("build-correction")
    assert result.status == "completed" and log == {"reference": [], "target": []}
    rec = calib._correction_store().get("Synthetic mini-LED", "SDR")
    assert rec.correction_file == calib._probe_match_commands()["ccmx_out"]
    assert Path(rec.correction_file).is_file() and not list(Path(rec.correction_file).parent.glob("*.tmp"))
    assert rec.correction_file.endswith(".ccmx") and rec.capture == "native-patches"
    assert rec.correction_kind == "ccmx" and rec.correction_sha256 == pmn.file_sha256(rec.correction_file)
    assert rec.reference_instrument == "X-Rite ColorMunki" and rec.colorimeter_display_type == "n"
    assert np.array(pmn.read_ccmx(rec.correction_file)) == pytest.approx(np.linalg.inv(ERROR), abs=2e-4)
    # the files the matrix was computed from stay in the run folder
    assert (calib.ctx.root / "probe_match" / "probe_match_reference.ti3").exists()
    assert (calib.ctx.root / "probe_match" / "probe_match_target.ti3").exists()


def test_a_native_build_resumed_without_the_flag_is_refused_not_switched_to_the_window(tmp_path: Path):
    calib, _ = _calibration(tmp_path, "native", {"probe-match:reference": "ready"})
    with pytest.raises(AdjudicationRequired):
        calib.run("build-correction")
    resumed, _ = _calibration(tmp_path, "native", {"probe-match:reference": "ready"}, native=False)
    result = resumed.run("build-correction")
    assert result.status == "aborted" and "--probe-capture native" in result.digest["message"]
    # and native capture without instruments wired is a message, not a crash
    bare, _ = _calibration(tmp_path, "bare", {})
    bare.native_probe = None
    result = bare.run("build-correction")
    assert result.status == "aborted" and "--dogegen-server" in result.digest["message"]


def test_a_native_hdr_ccss_reads_hdr_patches_with_the_spectrometer_only(tmp_path: Path):
    calib, log = _calibration(tmp_path, "ccss", {"probe-match:reference": "ready", "probe-match:build": "done"},
                              mode="HDR", kind="ccss", transfer=PQ)
    result = calib.run("build-correction")
    assert result.status == "completed"
    assert log["reference"][0] == (712, 712, 712) and log["target"] == []            # PQ codes; no swap
    rec = calib._correction_store().get("Synthetic mini-LED", "HDR")
    assert rec.correction_kind == "ccss" and rec.correction_file.endswith(".ccss")
    assert calib._correction_store().get("Synthetic mini-LED", "SDR") is None        # the other mode is untouched


def test_reads_that_disagree_by_patch_recommend_keeping_the_current_correction(tmp_path: Path):
    calib, _ = _calibration(tmp_path, "slip", {"probe-match:reference": "ready", "probe-match:swap": "ready"})
    good = calib.native_probe.target_measure

    def slipped(patch):
        r = good(patch)
        k = 0.4 if patch.label == "probe-blue" else 1.0
        return Reading(xyz=tuple(v * k for v in r.xyz), yxy=None, ok=True)

    calib.native_probe.target_measure = slipped
    with pytest.raises(AdjudicationRequired) as build:
        calib.run("build-correction")
    assert build.value.request.recommendation == "skip" and "differs by patch" in build.value.request.question


def test_a_spectrometer_that_cannot_read_aborts_the_build_with_its_error(tmp_path: Path):
    calib, _ = _calibration(tmp_path, "dead", {"probe-match:reference": "ready"})
    calib.native_probe.reference_measure = lambda p: Reading(xyz=None, yxy=None, ok=False,
                                                             error="needs a calibration")
    result = calib.run("build-correction")
    assert result.status == "aborted" and "needs a calibration" in result.digest["message"]


def test_the_reference_seam_says_how_the_spectrometer_is_calibrated_for_its_stored_calibration_reads(
        tmp_path: Path):
    """The live spectrometer is read with ``spotread -N`` (its stored calibration): the one-shot
    command that makes that calibration belongs in the seam that asks for it, not only in a field
    nobody was shown."""
    hint = "C:/argyll/spotread.exe -c 2 -e -H   (calibrate on the tile when it asks, take one reading, quit with q)"
    calib, log = _calibration(tmp_path, "hint", {})
    calib.native_probe.calibrate_hint = hint
    with pytest.raises(AdjudicationRequired) as first:
        calib.run("build-correction")
    request = first.value.request
    assert request.key == "probe-match:reference" and request.digest["calibrate_hint"] == hint
    assert hint in request.question and "stored calibration" in request.question and log["reference"] == []
    # injected instruments that need no such step say nothing about one
    plain, _ = _calibration(tmp_path, "plain", {})
    with pytest.raises(AdjudicationRequired) as first:
        plain.run("build-correction")
    assert "calibrate_hint" not in first.value.request.digest
    assert "stored calibration" not in first.value.request.question
    # the live seams carry the command for the profile's spectrometer port
    seams = pmn.live_seams(presenter=None, argyll=SimpleNamespace(spotread="C:/argyll/spotread.exe"), spectro_port=2,
                           colorimeter_port=1, out_dir=tmp_path / "live", high_res=True)
    assert seams.calibrate_hint.startswith("C:/argyll/spotread.exe -c 2 -e -H")


_WHITE_SP = ('SPECT   \n\nDESCRIPTOR "Argyll Spectral power/reflectance information"\nMEAS_TYPE "EMISSION"\n'
             'SPECTRAL_BANDS "4"\nSPECTRAL_START_NM "380.000000"\nSPECTRAL_END_NM "730.000000"\n'
             'SPECTRAL_NORM "1.000000"\n\nNUMBER_OF_FIELDS 4\nBEGIN_DATA_FORMAT\nSPEC_380 SPEC_497 SPEC_613 SPEC_730 \n'
             'END_DATA_FORMAT\n\nNUMBER_OF_SETS 1\nBEGIN_DATA\n0.2 0.9 0.7 0.1 \nEND_DATA\n')
_ALL_DONE = {"probe-match:reference": "ready", "probe-match:swap": "ready", "probe-match:build": "done"}


def _with_spectral_files(calib, folder: Path, *, white: str | None = _WHITE_SP):
    """Make the injected spectrometer name a ``.sp`` file per patch, as the live one does
    (``spotread -O``). ``white`` is the white patch's file content (None: no file is written)."""
    plain = calib.native_probe.reference_measure
    folder.mkdir(parents=True, exist_ok=True)

    def measure(patch):
        reading = plain(patch)
        sp = folder / f"{patch.label}.sp"
        if patch.label != pmn.WHITE_LABEL or white is not None:
            sp.write_text(_WHITE_SP if patch.label != pmn.WHITE_LABEL else white, encoding="utf-8")
        return Reading(xyz=reading.xyz, yxy=reading.yxy, ok=True, raw={**reading.raw, "spectral_file": str(sp)})

    calib.native_probe.reference_measure = measure


def test_the_native_captures_white_spectrum_is_recorded_as_the_displays_white_spd(tmp_path: Path):
    """A window build records the white SPD it captured beside the correction (``spd_file``: the
    correction's reference AND the SPD-derived white). The native build read that spectrum too
    (the spectrometer's white patch) and passed an empty name on."""
    calib, _ = _calibration(tmp_path, "white", _ALL_DONE)
    captured = calib.ctx.root / "probe_match" / "reference"
    _with_spectral_files(calib, captured)
    durable = Path(calib._probe_match_commands()["white_sp"])
    assert calib.run("build-correction").status == "completed"
    rec = calib._correction_store().get("Synthetic mini-LED", "SDR")
    assert rec.spd_file == str(durable) and rec.capture == "native-patches"
    # kept beside the correction (not only in the run folder, which a prune removes), byte for byte
    assert durable.read_bytes() == (captured / "probe-white.sp").read_bytes()
    assert durable.parent == Path(rec.correction_file).parent and not list(durable.parent.glob("*.tmp"))


def test_a_native_build_without_a_usable_white_spectrum_keeps_the_spd_the_store_had(tmp_path: Path):
    prior = tmp_path / "earlier_white.sp"
    prior.write_text(_WHITE_SP, encoding="utf-8")
    for name, white in (("none", None), ("empty", ""), ("garbage", "not a spectrum\n")):
        calib, _ = _calibration(tmp_path, name, _ALL_DONE)
        calib._correction_store().record(CorrectionRecord(display="Synthetic mini-LED", mode="SDR",
                                                          spd_file=str(prior), white_xy=[0.3127, 0.329]))
        _with_spectral_files(calib, calib.ctx.root / "probe_match" / "reference", white=white)
        assert calib.run("build-correction").status == "completed"
        rec = calib._correction_store().get("Synthetic mini-LED", "SDR")
        assert rec.spd_file == str(prior) and rec.correction_file.endswith(".ccmx"), name
    # injected instruments that name no file at all, and a store with no SPD: as before
    bare, _ = _calibration(tmp_path / "apart", "bare", _ALL_DONE)
    assert bare.run("build-correction").status == "completed"
    assert bare._correction_store().get("Synthetic mini-LED", "SDR").spd_file is None


def test_a_skipped_native_build_leaves_the_white_spd_beside_the_correction_alone(tmp_path: Path):
    for choice, expected_status in (("skip", "completed"), ("abort", "aborted")):
        calib, _ = _calibration(tmp_path / choice, choice, {**_ALL_DONE, "probe-match:build": choice})
        _with_spectral_files(calib, calib.ctx.root / "probe_match" / "reference")
        cmds = calib._probe_match_commands()
        ccmx_out = Path(cmds["ccmx_out"])
        ccmx_out.parent.mkdir(parents=True, exist_ok=True)
        ccmx_out.write_text("the correction already in use\n", encoding="utf-8")
        durable = Path(cmds["white_sp"])
        durable.write_text("the white SPD of the correction in use\n", encoding="utf-8")
        assert calib.run("build-correction").status == expected_status, choice
        assert ccmx_out.read_text(encoding="utf-8") == "the correction already in use\n", choice
        assert durable.read_text(encoding="utf-8") == "the white SPD of the correction in use\n", choice
        assert not list(ccmx_out.parent.glob("*.tmp")), choice
        assert calib._correction_store().get("Synthetic mini-LED", "SDR") is None, choice


def test_an_accepted_native_build_replaces_existing_ccmx_atomically_and_aborts_if_staged_missing(tmp_path: Path):
    calib, _ = _calibration(tmp_path, "replace", _ALL_DONE)
    ccmx_out = Path(calib._probe_match_commands()["ccmx_out"])
    ccmx_out.parent.mkdir(parents=True, exist_ok=True)
    ccmx_out.write_text("prior correction bytes\n", encoding="utf-8")
    assert calib.run("build-correction").status == "completed"
    rec = calib._correction_store().get("Synthetic mini-LED", "SDR")
    assert rec is not None and rec.correction_file == str(ccmx_out)
    assert ccmx_out.read_text(encoding="utf-8") != "prior correction bytes\n"
    assert rec.correction_sha256 == pmn.file_sha256(ccmx_out)
    assert np.array(pmn.read_ccmx(ccmx_out)) == pytest.approx(np.linalg.inv(ERROR), abs=2e-4)
    assert not list(ccmx_out.parent.glob("*.tmp"))

    # Pause at probe-match:build, remove the staged artifact before resuming =done: must abort
    # without touching the pre-existing durable correction or recording a broken store entry.
    missing, _ = _calibration(tmp_path / "missing", "missing",
                              {"probe-match:reference": "ready", "probe-match:swap": "ready"})
    prior = Path(missing._probe_match_commands()["ccmx_out"])
    prior.parent.mkdir(parents=True, exist_ok=True)
    prior.write_text("prior correction kept intact\n", encoding="utf-8")
    with pytest.raises(AdjudicationRequired) as paused:
        missing.run("build-correction")
    staged = Path(paused.value.request.digest["build"]["output"])
    assert staged.is_file() and staged != prior
    assert prior.read_text(encoding="utf-8") == "prior correction kept intact\n"
    staged.unlink()
    resumed, _ = _calibration(tmp_path / "missing", "missing", _ALL_DONE)
    aborted = resumed.run("build-correction")
    assert aborted.status == "aborted" and "left untouched" in aborted.digest["message"]
    assert prior.read_text(encoding="utf-8") == "prior correction kept intact\n"
    assert resumed._correction_store().get("Synthetic mini-LED", "SDR") is None


def test_a_ccmx_without_a_base_calibration_is_refused_before_anyone_places_an_instrument(tmp_path: Path):
    for name, kw, said in (
            ("unstated", {"probe": {"colorimeter_display_type": None, "display_tech": "u"}},
             "probe_match.colorimeter_display_type"),
            ("oled", {"tech": "WOLED", "probe": {"colorimeter_display_type": None}},
             "probe_match.colorimeter_display_type: r"),
            ("odd", {"probe": {"colorimeter_display_type": "x"}}, "quirks.probe_match_base_id")):
        calib, log = _calibration(tmp_path, name, _ALL_DONE, **kw)
        result = calib.run("build-correction")
        assert result.status == "aborted" and said in result.digest["message"], name
        assert log == {"reference": [], "target": []}
    # an LCD recipe without a -y type builds on the instrument's default calibration
    lcd, _ = _calibration(tmp_path, "lcd", _ALL_DONE, probe={"colorimeter_display_type": None})
    assert lcd.run("build-correction").status == "completed"
    target = pmn.read_ti3(lcd.ctx.root / "probe_match" / "probe_match_target.ti3")["keywords"]
    assert target["DISPLAY_TYPE_BASE_ID"] == "1" and target["DISPLAY_TYPE_REFRESH"] == "NO"
    # the profile's own base id carries a type the table does not know
    quirk, _ = _calibration(tmp_path, "quirk", _ALL_DONE, probe={"colorimeter_display_type": "x"})
    quirk.display = replace(quirk.display, quirks={**quirk.display.quirks, "probe_match_base_id": 4})
    assert quirk.run("build-correction").status == "completed"
    assert pmn.read_ti3(quirk.ctx.root / "probe_match" / "probe_match_target.ti3")["keywords"][
        "DISPLAY_TYPE_BASE_ID"] == "4"


def test_a_native_ccss_of_an_emissive_panel_is_a_refresh_one_through_the_stage(tmp_path: Path):
    decisions = {"probe-match:reference": "ready", "probe-match:build": "done"}
    oled, _ = _calibration(tmp_path, "oled", decisions, tech="WOLED", kind="ccss",
                           probe={"colorimeter_display_type": None})
    oled.patch_window_report = {"area_pct": 10.0, "patch_size_pct": 32, "source": "daemon"}
    assert oled.run("build-correction").status == "completed"
    assert _refresh_of(oled.ctx.root / "probe_match" / "probe_match_reference.ti3") == "YES"
    rec = oled._correction_store().get("Synthetic mini-LED", "SDR")
    assert 'DISPLAY_TYPE_REFRESH "YES"' in Path(rec.correction_file).read_text(encoding="utf-8")
    lcd, _ = _calibration(tmp_path, "lcd", decisions, kind="ccss")
    assert lcd.run("build-correction").status == "completed"
    assert _refresh_of(lcd.ctx.root / "probe_match" / "probe_match_reference.ti3") == "NO"


def test_auto_is_refused_for_a_native_build_like_for_any_measuring_run():
    assert not _auto_on_live_measuring_run(SimpleNamespace(auto=True, abort=False, flow="build-correction",
                                                           probe_capture=None))
    assert _auto_on_live_measuring_run(SimpleNamespace(auto=True, abort=False, flow="build-correction",
                                                       probe_capture="native"))
    assert _auto_on_live_measuring_run(SimpleNamespace(auto=True, abort=False, flow="full", probe_capture=None))


# ---------------------------------------------------------------------------------------------
# the ccxxmake window on an emissive panel, the raw seam, the per-display slot, the display type
# ---------------------------------------------------------------------------------------------

def test_the_ccxxmake_window_is_not_scaled_up_on_an_emissive_panel(tmp_path: Path):
    oled, _ = _calibration(tmp_path, "oled", {}, tech="WOLED", native=False, patch_scale=8)
    cmds = oled._probe_match_commands()
    assert "-P" not in cmds["ccxxmake_argv"] and "power limiter" in cmds["window_guard"]
    lcd, _ = _calibration(tmp_path, "lcd", {}, native=False, patch_scale=8)
    cmds = lcd._probe_match_commands()
    assert cmds["ccxxmake_argv"][cmds["ccxxmake_argv"].index("-P") + 1] == "0.5,0.5,8" and "window_guard" not in cmds
    # a native build on an emissive panel asks about a full-field window before anything is read
    native, log = _calibration(tmp_path, "oled_native", {}, tech="WOLED")
    native.patch_window_report = {"area_pct": 100.0, "patch_size_pct": 100, "source": "daemon"}
    with pytest.raises(AdjudicationRequired) as first:
        native.run("build-correction")
    assert first.value.request.key == "probe-match:reference" and first.value.request.recommendation == "abort"
    assert "FULL FIELD" in first.value.request.question and log["reference"] == []


def test_metering_an_emissive_panel_raw_is_not_the_recommended_way_on(tmp_path: Path):
    digest = {"correction_resolution": {"source": "none", "mode": "SDR", "other_modes": []}, "correction": {}}
    oled, _ = _calibration(tmp_path, "oled", {}, tech="QD-OLED", native=False)
    oled.calib["flow"] = "full"
    question, recommendation, reason = oled._correction_resolution_question(digest)
    assert (recommendation, reason) == ("abort", "raw_none") and "probe_match_native record" in question
    lcd, _ = _calibration(tmp_path, "lcd", {}, native=False)
    lcd.calib["flow"] = "full"
    assert lcd._correction_resolution_question(digest)[1:] == ("proceed", "raw_none")      # as before


def test_a_ccss_is_recorded_for_one_display_and_one_mode(tmp_path: Path):
    ccss = tmp_path / "WOLED_native.ccss"
    ccss.write_text('CCSS   \n\nDESCRIPTOR "a panel family"\n', encoding="utf-8")
    store_path = tmp_path / "correction_store.json"
    store = CorrectionStore.load(store_path)
    store.record(CorrectionRecord(display="LG OLED", mode="HDR", white_xy=[0.3127, 0.329], white_provenance="numeric"))
    untouched = json.loads(store_path.read_text(encoding="utf-8"))
    assert "correction_kind" not in untouched["displays"]["LG OLED"]["HDR"]       # old records keep their shape
    rec = pmn.record_correction_file(store, display="LG OLED", mode="HDR", file=ccss,
                                     reference_instrument="a published spectral set", colorimeter_display_type="r")
    assert (rec.correction_kind, rec.capture, rec.colorimeter_display_type) == ("ccss", "recorded-file", "r")
    assert rec.correction_sha256 == pmn.file_sha256(ccss) and rec.white_xy == [0.3127, 0.329]
    again = CorrectionStore.load(store_path)
    assert again.get("LG OLED", "HDR").correction_file == str(ccss.resolve())
    assert again.get("LG OLED", "SDR") is None and again.get("Other display", "HDR") is None
    # a writer that knows nothing of these facts (the white-point stage) does not erase them
    again.record(CorrectionRecord(display="LG OLED", mode="HDR", correction_file=str(ccss.resolve()),
                                  white_xy=[0.31, 0.33]))
    kept = CorrectionStore.load(store_path).get("LG OLED", "HDR")
    assert kept.correction_kind == "ccss" and kept.correction_sha256 == rec.correction_sha256
    # ... and a NEW file in the slot starts clean
    again.record(CorrectionRecord(display="LG OLED", mode="HDR", correction_file=str(tmp_path / "other.ccmx")))
    assert CorrectionStore.load(store_path).get("LG OLED", "HDR").correction_kind is None
    for bad, why in ((tmp_path / "x.icc", "a .ccss or a .ccmx"), (tmp_path / "missing.ccss", "no such correction")):
        with pytest.raises(ValueError, match=why):
            pmn.record_correction_file(store, display="LG OLED", mode="HDR", file=bad)
    (tmp_path / "fake.ccss").write_text("hello\n", encoding="utf-8")
    with pytest.raises(ValueError, match="signature"):
        pmn.record_correction_file(store, display="LG OLED", mode="HDR", file=tmp_path / "fake.ccss")
    # the command line does the same
    assert pmn.main(["record", "--store", str(store_path), "--display", "LG OLED", "--mode", "SDR",
                     "--file", str(ccss), "--display-type", "r"]) == 0
    assert CorrectionStore.load(store_path).get("LG OLED", "SDR").correction_kind == "ccss"
    assert pmn.main(["record", "--store", str(store_path), "--display", "LG OLED", "--mode", "SDR",
                     "--file", str(tmp_path / "missing.ccss")]) == 1


def test_the_colorimeter_is_read_in_the_display_type_its_correction_was_built_for():
    rec = CorrectionRecord(display="d", mode="HDR", correction_file="C:/argyll/a.ccss", colorimeter_display_type="r")
    assert meter_display_type_for(rec, "C:/argyll/a.ccss", "n") == "r"       # the active file's own record wins
    assert meter_display_type_for(rec, "C:/argyll/other.ccmx", "n") == "n"   # a record about another file does not
    assert meter_display_type_for(None, "C:/argyll/a.ccmx", "n") == "n"      # the display's recipe type
    assert meter_display_type_for(None, None, None) is None                  # nothing stated: no -y, as before
