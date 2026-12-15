"""Unit tests for the built-in 3-page visual PDF calibration report generator."""

from __future__ import annotations

import json
import re
from pathlib import Path
from typing import Any

import pytest

import dlc.report as top_report
from dlc.pdf_report import (
    default_pdf_path,
    extract_report_model,
    generate_pdf_report,
    main,
)


def _count_pdf_pages(pdf_path: Path) -> int:
    data = pdf_path.read_bytes()
    assert data.startswith(b"%PDF-"), "output is not a valid PDF file"
    # Match leaf `/Type /Page` entries (excluding `/Type /Pages`)
    return len(re.findall(rb"/Type\s*/Page\b(?!s)", data))


def _d65_xyz(y_nits: float) -> list[float]:
    # D65 white (0.3127, 0.3290) -> X = Y * x/y, Z = Y * (1-x-y)/y
    x, y = 0.3127, 0.3290
    return [y_nits * (x / y), y_nits, y_nits * ((1.0 - x - y) / y)]


def _xy_to_xyz(x: float, y: float, lum: float) -> list[float]:
    return [lum * (x / y), lum, lum * ((1.0 - x - y) / y)]


def _make_sdr_patch_metrics() -> list[dict[str, Any]]:
    rows: list[dict[str, Any]] = []
    # Grayscale ramp from near-black to 120 nits
    for code in (0.0, 0.1, 0.2, 0.35, 0.5, 0.7, 0.85, 1.0):
        ty = 120.0 * (code ** 2.2)
        my = max(0.08, ty * (1.0 + 0.004 * (0.5 - code)))
        rows.append({
            "rgb": [code, code, code],
            "target_xyz": _d65_xyz(max(0.05, ty)),
            "measured_xyz": _d65_xyz(my),
            "de2000": 0.24 + 0.12 * code,
            "grayscale": True,
            "gamut_clamped": False,
        })
    # Six chromatic hue families across luminance bands
    hue_samples = [
        ([0.85, 0.15, 0.15], (0.60, 0.33), 26.0, 0.31),  # Red
        ([0.85, 0.80, 0.15], (0.42, 0.50), 88.0, 0.28),  # Yellow
        ([0.15, 0.85, 0.20], (0.31, 0.58), 72.0, 0.34),  # Green
        ([0.15, 0.82, 0.85], (0.23, 0.33), 78.0, 0.25),  # Cyan
        ([0.15, 0.20, 0.90], (0.16, 0.08), 8.5, 0.62),   # Blue
        ([0.82, 0.18, 0.82], (0.32, 0.17), 34.0, 0.29),  # Magenta
        ([0.30, 0.10, 0.10], (0.52, 0.33), 0.7, 0.38),   # Near-black red
        ([0.95, 0.92, 0.88], (0.32, 0.33), 108.0, 0.33), # Bright >100 nit
    ]
    for rgb, (cx, cy), lum, de in hue_samples:
        rows.append({
            "rgb": rgb,
            "target_xyz": _xy_to_xyz(cx, cy, lum),
            "measured_xyz": _xy_to_xyz(cx + 0.0008, cy - 0.0006, lum * 0.997),
            "de2000": de,
            "grayscale": False,
            "gamut_clamped": False,
        })
    return rows


def test_sdr_full_run_generates_three_page_pdf(tmp_path: Path) -> None:
    run_dir = tmp_path / "20261214_210000_sdr_generic_lcd"
    (run_dir / "live").mkdir(parents=True)
    (run_dir / "reports").mkdir(parents=True)

    patches = _make_sdr_patch_metrics()
    (run_dir / "reports" / "verification_iter00_patch_metrics.json").write_text(
        json.dumps(patches), encoding="utf-8"
    )
    ver_metrics = {
        "metric": "dE2000",
        "within_quality": True,
        "quality_targets": {"avg_de2000": 1.5, "p95_de2000": 3.0, "max_de2000": 5.0, "white_de2000": 2.0},
        "grayscale_avg_de2000": 0.29,
        "white_de2000": 0.36,
        "sdr_white": {"white_nits": 119.6},
        "gate": {
            "passed": True,
            "checks": {
                "core_avg": True,
                "core_p95": True,
                "core_max": True,
                "white": True,
                "tube_avg": True,
                "held_out_avg": True,
            },
            "scored": {
                "core_avg": 0.32,
                "core_p95": 0.60,
                "core_max": 0.62,
                "core_n": 16,
                "white": 0.36,
                "tube_avg": 0.28,
                "n_signals": 16,
                "n_reads": 16,
            },
        },
    }
    (run_dir / "reports" / "verification_iter00_metrics.json").write_text(
        json.dumps(ver_metrics), encoding="utf-8"
    )
    held_out = {
        "available": True,
        "held_out": {"n": 8, "avg": 0.33, "p95": 0.59},
        "coincident": {"n": 6, "avg": 0.29, "p95": 0.48},
        "near": {"n": 2, "avg": 0.35, "p95": 0.41},
        "strict_held_out": {"n": 8, "avg": 0.33, "p95": 0.59},
        "fresh_draws": {"n": 4, "avg": 0.30, "p95": 0.44},
    }
    (run_dir / "reports" / "verification_iter00_held_out.json").write_text(
        json.dumps(held_out), encoding="utf-8"
    )
    dlc_state = {
        "monitor": 0,
        "mode": "SDR",
        "started_at": "2026-12-14T21:00:00Z",
        "stages": {
            "preflight": {
                "data": {
                    "display": {"name": "LG UltraGear 27GP850"},
                    "gamut": {
                        "native_primaries": {
                            "R": [0.678, 0.315],
                            "G": [0.258, 0.685],
                            "B": [0.149, 0.061],
                        }
                    },
                    "correction": {"file": "WLED_Family.ccss", "made": "2026-10-01"},
                }
            },
            "calibrate": {
                "data": {
                    "output_depth": {"bits": 10},
                    "patch_window_size": {"area_pct": 100.0},
                    "display_refresh": {"hz": 165},
                    "stage_scores": {
                        "raw": {"metric": "dE2000", "avg": 3.85, "p95": 8.40, "max": 11.2, "white": 2.10},
                        "post-mhc": {"metric": "dE2000", "avg": 0.64, "p95": 1.45, "max": 2.20, "white": 0.41},
                    },
                    "viewing_layers": {"before": {"desktop_gamma": False}},
                }
            },
            "verify": {"data": ver_metrics},
        },
    }
    (run_dir / "dlc_state.json").write_text(json.dumps(dlc_state), encoding="utf-8")
    (run_dir / "workflow.log").write_text(
        "Installed MHC profile: DesktopLUT_Mon0_SDR_12345.icm\n"
        "Applied 3D LUT: 2026-12-14_LG27GP850_SDR_sRGB_g22_120n.cube\n",
        encoding="utf-8",
    )

    model = extract_report_model(run_dir)
    assert model["display"] == "LG UltraGear 27GP850"
    assert model["is_hdr"] is False
    assert model["metric"] == "ΔE2000"
    assert model["gate_passed"] is True
    assert model["gate_badge"] == "6 / 6 GATES PASSED"
    assert model["held_out_available"] is True
    assert model["gamut"]["present"] is True
    assert model["deliverables"]["mhc_profile"] == "DesktopLUT_Mon0_SDR_12345.icm"
    assert model["deliverables"]["cube_name"] == "2026-12-14_LG27GP850_SDR_sRGB_g22_120n.cube"
    assert [b["share_pct"] for b in model["bands"]] == [33, 28, 36, 3]
    assert all(h["n"] >= 1 for h in model["hue_families"])

    out_pdf = tmp_path / "out" / "sdr_lcd.pdf"
    written = generate_pdf_report(run_dir, out_pdf)
    assert written == out_pdf
    assert _count_pdf_pages(written) == 3


def test_hdr_oled_windowed_run_separates_gamut_clamped_and_core_counts(tmp_path: Path) -> None:
    run_dir = tmp_path / "20261215_010000_hdr_qd_oled"
    (run_dir / "reports").mkdir(parents=True)

    patches: list[dict[str, Any]] = []
    # Grayscale PQ steps across all 5 HDR bands (<1, 1-10, 10-100, 100-203, >203)
    for sig, lum, de in [
        (0.08, 0.35, 1.15),
        (0.22, 4.5, 1.05),
        (0.42, 45.0, 1.22),
        (0.56, 160.0, 1.35),
        (0.72, 620.0, 1.48),
        (0.76, 845.0, 1.25),
    ]:
        patches.append({
            "rgb": [sig, sig, sig],
            "target_xyz": _d65_xyz(lum),
            "measured_xyz": _d65_xyz(lum * 1.003),
            "de2000": de,
            "grayscale": True,
            "gamut_clamped": False,
        })
    # In-gamut chromatic patches + out-of-gamut Rec.2020 boundary patches
    for idx, (rgb, (cx, cy), lum, de, clamped) in enumerate([
        ([0.70, 0.20, 0.20], (0.64, 0.33), 90.0, 1.62, False),
        ([0.20, 0.70, 0.25], (0.29, 0.61), 140.0, 1.44, False),
        ([0.20, 0.25, 0.75], (0.15, 0.07), 28.0, 1.51, False),
        ([0.92, 0.02, 0.02], (0.708, 0.292), 180.0, 5.80, True),
        ([0.02, 0.94, 0.02], (0.170, 0.797), 420.0, 6.40, True),
    ]):
        patches.append({
            "rgb": rgb,
            "target_xyz": _xy_to_xyz(cx, cy, lum + idx),
            "measured_xyz": _xy_to_xyz(cx * 0.98, cy * 0.98, lum + idx),
            "de2000": de,
            "grayscale": False,
            "gamut_clamped": clamped,
        })

    (run_dir / "reports" / "verification_iter00_patch_metrics.json").write_text(
        json.dumps(patches), encoding="utf-8"
    )
    ver_metrics = {
        "metric": "dE_ITP",
        "within_quality": True,
        "white_de2000": 1.25,
        "practical": {
            "per_signal": {
                "n_signals": 11,
                "n_reads": 11,
                "core": {"avg": 1.31, "p95": 1.58, "max": 1.62, "n": 6},
                "limits": {"avg": 1.41, "p95": 1.51, "max": 1.51, "n": 3},
                "clamped": {"avg": 6.10, "p95": 6.37, "max": 6.40, "n": 2},
                "tube": {"avg": 1.25, "p95": 1.46, "max": 1.48, "n": 6},
            }
        },
    }
    (run_dir / "reports" / "verification_iter00_metrics.json").write_text(
        json.dumps(ver_metrics), encoding="utf-8"
    )
    dlc_state = {
        "monitor": 1,
        "mode": "HDR",
        "started_at": "2026-12-15T01:00:00Z",
        "stages": {
            "preflight": {
                "data": {
                    "display": {"name": "Samsung Odyssey OLED G80SD"},
                    "gamut": {
                        "native_primaries": {
                            "R": [0.681, 0.318],
                            "G": [0.262, 0.692],
                            "B": [0.148, 0.058],
                        }
                    },
                    "correction": {"file": "i1display_pro_qd_oled.ccmx", "made": "2026-11-20"},
                }
            },
            "calibrate": {
                "data": {
                    "hdr_target": {"peak_nits": 850.0},
                    "mhc_digest": {"peak_chroma": {"resolved_peak_nits": 992.0}},
                    "output_depth": {"bits": 10},
                    "patch_window_size": {"area_pct": 10.0},
                    "display_refresh": {"hz": 240},
                    "stage_scores": {
                        # Raw 10,000-nit PQ white error above panel ceiling should be capped on Chart 1A
                        "raw": {"metric": "dE_ITP", "avg": 14.2, "p95": 28.0, "max": 140.0, "white": 128.4},
                        "post-mhc": {"metric": "dE_ITP", "avg": 3.8, "p95": 8.9, "max": 16.0, "white": 0.9},
                    },
                }
            },
            "verify": {"data": ver_metrics},
        },
    }
    (run_dir / "dlc_state.json").write_text(json.dumps(dlc_state), encoding="utf-8")

    model = extract_report_model(run_dir)
    assert model["is_hdr"] is True
    assert model["metric"] == "ΔE ITP"
    assert model["calibrated_peak"] == pytest.approx(850.0)
    assert model["native_peak"] == pytest.approx(992.0)
    assert model["condition_label"] == "10-bit 10% window 240 Hz"
    assert model["clamped_count"] == 2
    assert model["clamped_avg"] == pytest.approx(6.10)
    assert model["scored"]["core_n"] == 6
    assert model["scored"]["in_gamut_n"] == 9
    # Out-of-gamut 5.80 / 6.40 errors must be excluded from in-gamut bands and hue families
    assert all(b["max"] < 2.0 for b in model["bands"])
    assert all(h["max"] < 2.0 for h in model["hue_families"] if h["n"] > 0)

    out_pdf = tmp_path / "hdr_oled.pdf"
    generate_pdf_report(run_dir, out_pdf)
    assert _count_pdf_pages(out_pdf) == 3


def test_minimal_verify_only_run_without_optional_artifacts(tmp_path: Path) -> None:
    """No live/charts.json, no held-out, no before_scores, no native primaries, no FALD, no SPD, custom white."""
    run_dir = tmp_path / "verify_only_dci_p3_custom_white"
    (run_dir / "reports").mkdir(parents=True)

    d55_x, d55_y = 0.3324, 0.3474
    patches = [
        {
            "rgb": [c, c, c],
            "target_xyz": _xy_to_xyz(d55_x, d55_y, max(0.2, 100.0 * (c ** 2.4))),
            "measured_xyz": _xy_to_xyz(d55_x, d55_y, max(0.2, 100.0 * (c ** 2.4) * 1.005)),
            "de2000": 0.42,
            "grayscale": True,
            "gamut_clamped": False,
        }
        for c in (0.15, 0.35, 0.60, 0.85, 1.0)
    ] + [
        {
            "rgb": [0.80, 0.25, 0.20],
            "target_xyz": _xy_to_xyz(0.62, 0.33, 24.0),
            "measured_xyz": _xy_to_xyz(0.62, 0.33, 24.1),
            "de2000": 0.55,
            "grayscale": False,
            "gamut_clamped": False,
        }
    ]
    (run_dir / "reports" / "verification_iter00_patch_metrics.json").write_text(
        json.dumps(patches), encoding="utf-8"
    )
    dlc_state = {
        "mode": "SDR",
        "colorspace": "Display P3",
        "transfer": "gamma",
        "gamma": 2.4,
        "white_point": [d55_x, d55_y],
        "stages": {
            "verify": {
                "data": {
                    "metric": "dE2000",
                    "within_quality": True,
                    "avg_de2000": 0.44,
                    "p95_de2000": 0.53,
                    "max_de2000": 0.55,
                    "white_de2000": 0.42,
                }
            }
        },
    }
    (run_dir / "dlc_state.json").write_text(json.dumps(dlc_state), encoding="utf-8")

    model = extract_report_model(run_dir)
    assert model["held_out_available"] is False
    assert model["gamut"]["present"] is False
    assert model["before_scores"] == {}
    assert model["target_cs_key"] == "Display P3"
    assert model["transfer_short"] == "γ2.4"
    assert "0.3324" in model["white_label"]
    assert model["meter_label"] == "Colorimeter (uncorrected)"
    assert model["deliverables"]["cube_name"] == "None (MHC-only)"
    # Synthesized grayscale and CIE points from patch_metrics
    assert len(model["grayscale"]) == 5
    assert all(p.get("jnd") is not None and p.get("r") is not None for p in model["grayscale"])
    assert len(model["cie_points"]) == 6

    out_pdf = tmp_path / "minimal_verify.pdf"
    generate_pdf_report(run_dir, out_pdf)
    assert _count_pdf_pages(out_pdf) == 3


def test_grayscale_only_and_failed_gate_renders_cleanly(tmp_path: Path) -> None:
    run_dir = tmp_path / "grayscale_only_failed_gate"
    (run_dir / "reports").mkdir(parents=True)

    patches = [
        {
            "rgb": [c, c, c],
            "target_xyz": _d65_xyz(max(0.1, 100.0 * (c ** 2.2))),
            "measured_xyz": _d65_xyz(max(0.1, 100.0 * (c ** 2.2) * 1.12)),
            "de2000": 2.4 + c,
            "grayscale": True,
            "gamut_clamped": False,
        }
        for c in (0.2, 0.5, 0.8, 1.0)
    ]
    (run_dir / "reports" / "verification_iter00_patch_metrics.json").write_text(
        json.dumps(patches), encoding="utf-8"
    )
    ver = {
        "metric": "dE2000",
        "within_quality": False,
        "white_de2000": 3.4,
        "gate": {
            "passed": False,
            "checks": {"core_avg": False, "core_p95": False, "white": False},
            "scored": {"core_avg": 2.95, "core_p95": 3.35, "core_max": 3.40, "core_n": 4, "white": 3.40},
        },
    }
    (run_dir / "dlc_state.json").write_text(
        json.dumps({"mode": "SDR", "stages": {"verify": {"data": ver}}}), encoding="utf-8"
    )

    model = extract_report_model(run_dir)
    assert model["gate_passed"] is False
    assert model["gate_badge"] == "0 / 3 GATES"
    assert all(h["n"] == 0 for h in model["hue_families"])

    out_pdf = tmp_path / "failed_gate.pdf"
    generate_pdf_report(run_dir, out_pdf)
    assert _count_pdf_pages(out_pdf) == 3


def test_results_folder_report_json_and_cross_metric_event_guard(tmp_path: Path) -> None:
    # 1. Standalone results folder containing report.json (legacy SDR "100-203" top band key)
    res_dir = tmp_path / "2026-12-15_WOLED_TV_SDR"
    res_dir.mkdir()
    report_payload = {
        "mode": "SDR",
        "display_name": "LG C4 WOLED 42",
        "timestamp": "2026-12-15T02:30:00Z",
        "target_colorspace": "srgb",
        "target_luminance": 100.0,
        "gamma": 2.2,
        "deliverables": {
            "profile_name": "DesktopLUT_WOLED_SDR.icm",
            "cube": "WOLED_SDR_100n.cube",
        },
        "before": {"metric": "dE2000", "avg_de2000": 4.2, "p95_de2000": 7.5, "max_de2000": 9.1, "white_de2000": 2.8},
        "verification": {
            "metric": "dE2000",
            "within_quality": True,
            "avg_de2000": 0.48,
            "p95_de2000": 0.95,
            "max_de2000": 1.32,
            "white_de2000": 0.35,
            "grayscale_avg_de2000": 0.40,
            "n_signals": 52,
            "n_reads": 52,
            "practical": {
                "bands": {
                    "<1": {"n": 6, "avg": 0.35, "p95": 0.70},
                    "1-10": {"n": 14, "avg": 0.51, "p95": 0.92},
                    "10-100": {"n": 28, "avg": 0.45, "p95": 0.88},
                    "100-203": {"n": 4, "avg": 0.49, "p95": 0.65},
                }
            },
        },
    }
    (res_dir / "report.json").write_text(json.dumps(report_payload), encoding="utf-8")

    model = extract_report_model(res_dir)
    assert model["display"] == "LG C4 WOLED 42"
    assert len(model["bands"]) == 4
    assert model["bands"][-1]["key"] == ">100"
    def_path = default_pdf_path(res_dir, model)
    assert def_path.parent == res_dir
    assert def_path.name == "LG_C4_WOLED_42_SDR_2026-12-15_Report.pdf"

    out_pdf = tmp_path / "woled_results.pdf"
    generate_pdf_report(res_dir, out_pdf)
    assert _count_pdf_pages(out_pdf) == 3

    # 2. HDR run with events.jsonl containing an accidental dE2000 stage event must ignore the wrong metric
    hdr_dir = tmp_path / "hdr_events_guard"
    hdr_dir.mkdir()
    events = [
        {
            "event": "seam",
            "data": {
                "key": "verify:accept",
                "digest": {
                    "before_scores": {
                        "raw": {"metric": "dE2000", "avg": 4.0, "p95": 8.0, "white": 1.5},
                        "post-mhc": {"metric": "dE_ITP", "avg": 3.2, "p95": 6.4, "white": 0.8},
                    }
                },
            },
        }
    ]
    (hdr_dir / "events.jsonl").write_text("\n".join(json.dumps(e) for e in events), encoding="utf-8")
    (hdr_dir / "dlc_state.json").write_text(
        json.dumps({
            "mode": "HDR",
            "stages": {"verify": {"data": {"metric": "dE_ITP", "avg_de2000": 1.6, "p95_de2000": 2.9, "max_de2000": 4.5}}},
        }),
        encoding="utf-8",
    )
    hdr_model = extract_report_model(hdr_dir)
    assert "raw" not in hdr_model["before_scores"]
    assert "post-mhc" in hdr_model["before_scores"]


def test_cli_main_and_report_module_exports(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    assert top_report.generate_pdf_report is generate_pdf_report
    assert top_report.extract_report_model is extract_report_model
    assert top_report.default_pdf_path is default_pdf_path
    assert callable(top_report.build_stage_report)

    # Missing path returns exit code 1
    assert main([str(tmp_path / "does_not_exist")]) == 1
    err = capsys.readouterr().err
    assert "dlc.pdf_report: error:" in err

    # Empty directory without calibration artifacts returns exit code 1
    empty_dir = tmp_path / "empty_run"
    empty_dir.mkdir()
    assert main([str(empty_dir)]) == 1
    err2 = capsys.readouterr().err
    assert "No verification results found" in err2

    # Valid run directory returns exit code 0 and writes PDF
    valid_dir = tmp_path / "cli_run"
    valid_dir.mkdir()
    (valid_dir / "dlc_state.json").write_text(
        json.dumps({
            "mode": "SDR",
            "started_at": "2026-12-15T00:00:00Z",
            "stages": {
                "preflight": {"data": {"display": {"name": "CLI Test Monitor"}}},
                "verify": {"data": {"avg_de2000": 0.5, "p95_de2000": 1.1, "max_de2000": 1.4, "white_de2000": 0.4}},
            },
        }),
        encoding="utf-8",
    )
    out_pdf = tmp_path / "cli_out.pdf"
    rc = main([str(valid_dir), "--out", str(out_pdf)])
    assert rc == 0
    out_msg = capsys.readouterr().out
    assert "Wrote" in out_msg
    assert _count_pdf_pages(out_pdf) == 3


def test_nested_calib_digest_backup_refresh_trim_and_file_arg(tmp_path: Path) -> None:
    run_dir = tmp_path / "20261214_154210_hdr_miniled_nested"
    (run_dir / "live").mkdir(parents=True)
    (run_dir / "reports").mkdir(parents=True)

    dlc_state = {
        "calib": {
            "hdr_target": {"peak_nits": 1500.0},
            "output_depth": {"bits": 10},
            "patch_window_size": {"area_pct": 100.0},
            "display_refresh": {"rate_hz": 120},
            "viewing_layers": {"before": {"fald": True}},
            "stages": {
                "preflight": {
                    "digest": {
                        "display": "MiniLED Reference 32",
                        "gamut": {"native_primaries": {"rx": 0.690, "ry": 0.305, "gx": 0.195, "gy": 0.740, "bx": 0.150, "by": 0.062}},
                    }
                },
                "build-install-mhc": {
                    "digest": {
                        "verified": True,
                        "peak_chroma": {"resolved_peak_nits": 1620.0},
                    }
                },
                "verify": {
                    "digest": {
                        "metric": "dE_ITP",
                        "within_quality": True,
                        "avg_de2000": 1.42,
                        "p95_de2000": 2.65,
                        "max_de2000": 4.10,
                        "white_de2000": 0.95,
                    }
                },
            },
        }
    }
    (run_dir / "dlc_state.json").write_text(json.dumps(dlc_state), encoding="utf-8")
    (run_dir / "desktoplut_backup.json").write_text(
        json.dumps({"refresh_trim": {"0:HDR": {"enabled": True}}}), encoding="utf-8"
    )
    (run_dir / "live" / "charts.json").write_text(
        json.dumps({
            "grayscale": [
                {"origin": "measure:verify", "signal": 0.25, "Y": 5.2, "tY": 5.1, "dY": 1.96, "jnd": 2.4, "r": 0.3, "g": -0.2, "b": -0.1, "cct": 6515, "de": 1.1},
                {"origin": "measure:verify", "signal": 0.60, "Y": 310.0, "tY": 309.0, "dY": 0.32, "jnd": 1.3, "r": 0.1, "g": 0.0, "b": -0.1, "cct": 6495, "de": 0.9},
                {"origin": "measure:verify", "signal": 0.80, "Y": 1498.0, "tY": 1500.0, "dY": -0.13, "jnd": 1.3, "r": 0.0, "g": 0.1, "b": -0.1, "cct": 6502, "de": 0.95},
            ],
            "stages_tone": [
                {
                    "stage": "measure:raw",
                    "points": [
                        {"Y": 5.0, "tY": 5.1, "dY": -2.0},
                        {"Y": 1480.0, "tY": 1500.0, "dY": -1.3},
                        {"Y": 1620.0, "tY": 4000.0, "dY": -59.5},  # Above-peak PQ clip filtered out
                    ],
                },
                {
                    "stage": "measure:verify",
                    "points": [
                        {"Y": 5.2, "tY": 5.1, "dY": 1.96},
                        {"Y": 310.0, "tY": 309.0, "dY": 0.32},
                        {"Y": 1498.0, "tY": 1500.0, "dY": -0.13},
                    ],
                },
            ],
            "cie": {
                "points": [
                    {"origin": "measure:verify", "sig": [0.7, 0.2, 0.2], "x": 0.63, "y": 0.33, "tx": 0.631, "ty": 0.330, "de": 1.4},
                ]
            },
        }),
        encoding="utf-8",
    )

    model = extract_report_model(run_dir)
    assert model["display"] == "MiniLED Reference 32"
    assert model["date"] == "2026-12-14"
    assert "FALD" in model["deliverables"]["layers_label"]
    assert "Refresh Trim" in model["deliverables"]["layers_label"]
    assert model["deliverables"]["mhc_profile"] == "Installed (HDR scanout MHC2)"

    # Non-report.json file argument raises ValueError
    with pytest.raises(ValueError, match="Expected a run directory"):
        extract_report_model(run_dir / "dlc_state.json")

    pdf_default = generate_pdf_report(run_dir)
    assert pdf_default == default_pdf_path(run_dir, model)
    assert _count_pdf_pages(pdf_default) == 3


def test_python_m_dlc_pdf_report_subprocess(tmp_path: Path) -> None:
    import os
    import subprocess
    import sys

    run_dir = tmp_path / "20261215_030000_sdr_subproc"
    run_dir.mkdir()
    (run_dir / "dlc_state.json").write_text(
        json.dumps({
            "mode": "SDR",
            "stages": {"verify": {"data": {"avg_de2000": 0.42, "p95_de2000": 0.88, "max_de2000": 1.15, "white_de2000": 0.31}}},
        }),
        encoding="utf-8",
    )
    out_pdf = tmp_path / "subproc_report.pdf"
    src_root = str(Path(__file__).resolve().parents[1] / "src")
    env = dict(os.environ)
    env["PYTHONPATH"] = src_root + (os.pathsep + env["PYTHONPATH"] if env.get("PYTHONPATH") else "")
    proc = subprocess.run(
        [sys.executable, "-m", "dlc.pdf_report", str(run_dir), "--out", str(out_pdf)],
        capture_output=True,
        text=True,
        env=env,
        check=False,
    )
    assert proc.returncode == 0, proc.stderr
    assert _count_pdf_pages(out_pdf) == 3

