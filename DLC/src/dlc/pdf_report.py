"""Visual 3-page PDF calibration report generator for SDR and HDR runs.

Produces a concise, self-contained engineering report from any DLC run directory
or deliverable results folder (`python -m dlc.pdf_report <run_dir> [--out <path>]`).
Works generically across LCD, mini-LED, WOLED, and QD-OLED runs without panel-specific
assumptions, adapting gracefully when optional data (held-out validation, native
primaries, before-stage baselines, FALD, SPD, or live charts) is absent.
"""

from __future__ import annotations

import argparse
import json
import math
import re
import sys
from pathlib import Path
from typing import Any, Sequence

import numpy as np

from .dashboard.practical import (
    FAMILIES,
    HDR_BANDS,
    SDR_BANDS,
    SURVEY_SHARE,
    coverage_uv,
    family_of,
)
from .gamut import STANDARD_PRIMARIES, gamut_coverage, target_primaries

CIE_LOCUS_DATA = [
    [0.1741, 0.0050], [0.1740, 0.0050], [0.1738, 0.0049], [0.1736, 0.0049],
    [0.1733, 0.0048], [0.1730, 0.0048], [0.1726, 0.0048], [0.1721, 0.0048],
    [0.1714, 0.0051], [0.1703, 0.0058], [0.1689, 0.0069], [0.1669, 0.0086],
    [0.1644, 0.0109], [0.1611, 0.0138], [0.1566, 0.0177], [0.1510, 0.0227],
    [0.1440, 0.0297], [0.1355, 0.0399], [0.1241, 0.0578], [0.1096, 0.0868],
    [0.0913, 0.1327], [0.0687, 0.2007], [0.0454, 0.2950], [0.0235, 0.4127],
    [0.0082, 0.5384], [0.0039, 0.6548], [0.0139, 0.7502], [0.0389, 0.8120],
    [0.0743, 0.8338], [0.1142, 0.8262], [0.1547, 0.8059], [0.1929, 0.7816],
    [0.2296, 0.7543], [0.2658, 0.7243], [0.3016, 0.6923], [0.3373, 0.6589],
    [0.3731, 0.6245], [0.4087, 0.5896], [0.4441, 0.5547], [0.4788, 0.5202],
    [0.5125, 0.4866], [0.5448, 0.4544], [0.5752, 0.4242], [0.6029, 0.3965],
    [0.6270, 0.3725], [0.6482, 0.3514], [0.6658, 0.3340], [0.6801, 0.3197],
    [0.6915, 0.3083], [0.7006, 0.2993], [0.7079, 0.2920], [0.7140, 0.2859],
    [0.7190, 0.2809], [0.7230, 0.2770], [0.7260, 0.2740], [0.7283, 0.2717],
    [0.7300, 0.2700], [0.7311, 0.2689], [0.7320, 0.2680], [0.7327, 0.2673],
    [0.7334, 0.2666], [0.7340, 0.2660], [0.7344, 0.2656], [0.7346, 0.2654],
    [0.7347, 0.2653],
]
CIE_LOCUS = np.array(CIE_LOCUS_DATA, dtype=float)

# Palette — clean neutral slate + semantic status colors
BG = "#F8FAFC"
CARD_BG = "#FFFFFF"
CARD_EDGE = "#E2E8F0"
INK = "#0F172A"
SUB_INK = "#334155"
MUTED = "#64748B"
GRID = "#E2E8F0"
HEADER_BG = "#0F172A"
ACCENT = "#2563EB"
TEAL = "#0D9488"
GREEN = "#16A34A"
GREEN_BG = "#DCFCE7"
AMBER = "#D97706"
AMBER_BG = "#FEF3C7"
VIOLET = "#7C3AED"
SLATE = "#94A3B8"

RC_STYLE = {
    "font.family": "sans-serif",
    "font.sans-serif": ["Segoe UI", "DejaVu Sans", "Arial"],
    "axes.edgecolor": "#CBD5E1",
    "axes.linewidth": 0.8,
    "axes.facecolor": CARD_BG,
    "figure.facecolor": BG,
    "text.color": INK,
    "axes.labelcolor": INK,
    "xtick.color": SUB_INK,
    "ytick.color": SUB_INK,
    "grid.color": GRID,
    "grid.linewidth": 0.6,
}

_LAYER_DISPLAY_NAMES = {
    "tonemap": "Tonemap",
    "desktop_gamma": "Desktop Gamma",
    "white_balance": "White Balance",
    "grayscale": "Grayscale",
    "fald": "FALD",
    "refresh_trim": "Refresh Trim",
}

# IEC 61966-2-1 XYZ -> linear sRGB matrix (for RGB balance fallback from XYZ)
_XYZ_TO_SRGB = (
    (3.2404542, -1.5371385, -0.4985314),
    (-0.9692660, 1.8760108, 0.0415560),
    (0.0556434, -0.2040259, 1.0572252),
)


# ---------------------------------------------------------------------------
# Math & formatting helpers
# ---------------------------------------------------------------------------

def _num(v: Any) -> float | None:
    if isinstance(v, bool) or not isinstance(v, (int, float)):
        return None
    f = float(v)
    return f if math.isfinite(f) else None


def _ellipsize(text: str, max_chars: int) -> str:
    s = str(text or "").strip()
    if len(s) <= max_chars:
        return s
    return s[: max(1, max_chars - 1)].rstrip() + "…"


def _fmt_de(val: float | None, is_hdr: bool) -> str:
    if val is None or not math.isfinite(val):
        return "—"
    if val >= 10.0:
        return f"{val:.1f}"
    return f"{val:.2f}" if is_hdr else f"{val:.3f}"


def _fmt_nits(val: float | None) -> str:
    if val is None or not math.isfinite(val):
        return "—"
    if val >= 1000.0:
        return f"{int(round(val)):,}"
    if val >= 100.0:
        return f"{val:.1f}" if abs(val - round(val)) >= 0.05 else f"{int(round(val))}"
    if val >= 1.0:
        return f"{val:.2f}" if abs(val - round(val)) >= 0.01 else f"{int(round(val))}"
    return f"{val:.3g}"


def _nit_tick_fmt(val: float, _pos: Any = None) -> str:
    if val <= 0 or not math.isfinite(val):
        return ""
    if val >= 1000.0:
        return f"{int(round(val)):,}"
    if val >= 1.0:
        return f"{int(round(val))}" if abs(val - round(val)) < 1e-6 else f"{val:g}"
    return f"{val:g}"


def _pq_oetf(y_nits: float) -> float:
    y = max(0.0, min(1.0, y_nits / 10000.0))
    if y <= 0.0:
        return 0.0
    m1 = 0.1593017578125
    m2 = 78.84375
    c1 = 0.8359375
    c2 = 18.8515625
    c3 = 18.6875
    ym = y ** m1
    return ((c1 + c2 * ym) / (1.0 + c3 * ym)) ** m2


def _pq_eotf(e: float) -> float:
    ev = max(0.0, min(1.0, e))
    if ev <= 0.0:
        return 0.0
    m1 = 0.1593017578125
    m2 = 78.84375
    c1 = 0.8359375
    c2 = 18.8515625
    c3 = 18.6875
    em = ev ** (1.0 / m2)
    num = max(0.0, em - c1)
    den = c2 - c3 * em
    if den <= 0.0:
        return 10000.0
    return 10000.0 * ((num / den) ** (1.0 / m1))


def jnd_luminance_pct(y_nits: float) -> float:
    """1 ΔE_ITP step on the I axis expressed as % luminance change (BT.2124 / Barten PQ)."""
    if y_nits <= 1e-6:
        return 10.0
    i_val = _pq_oetf(y_nits)
    y_up = _pq_eotf(min(1.0, i_val + 1.0 / 720.0))
    return 100.0 * (y_up - y_nits) / y_nits


def _cct_mccamy(x: float, y: float) -> float | None:
    denom = 0.1858 - y
    if abs(denom) < 1e-6:
        return None
    n = (x - 0.3320) / denom
    cct = 449.0 * (n ** 3) + 3525.0 * (n ** 2) + 6823.3 * n + 5520.33
    return cct if 1000.0 <= cct <= 50000.0 else None


def _xyz_to_xy(xyz: Sequence[float]) -> tuple[float, float] | None:
    if len(xyz) < 3:
        return None
    s = float(xyz[0]) + float(xyz[1]) + float(xyz[2])
    if s <= 1e-9:
        return None
    return (float(xyz[0]) / s, float(xyz[1]) / s)


def _xyz_rgb_balance_pct(xyz: Sequence[float], white_xy: tuple[float, float]) -> tuple[float, float, float] | None:
    """Per-channel % deviation from target white at the same luminance Y."""
    if len(xyz) < 3 or float(xyz[1]) <= 1e-6 or white_xy[1] <= 1e-6:
        return None
    y = float(xyz[1])
    wx, wy = white_xy
    ref_xyz = (y * wx / wy, y, y * (1.0 - wx - wy) / wy)

    def to_lin(v: Sequence[float]) -> list[float]:
        return [
            _XYZ_TO_SRGB[r][0] * float(v[0])
            + _XYZ_TO_SRGB[r][1] * float(v[1])
            + _XYZ_TO_SRGB[r][2] * float(v[2])
            for r in range(3)
        ]

    meas_rgb = to_lin(xyz)
    ref_rgb = to_lin(ref_xyz)
    if any(abs(c) <= 1e-9 for c in ref_rgb):
        return None
    ratios = [meas_rgb[i] / ref_rgb[i] for i in range(3)]
    mean_ratio = sum(ratios) / 3.0
    if mean_ratio <= 1e-9:
        return None
    return tuple(100.0 * (ratios[i] / mean_ratio - 1.0) for i in range(3))  # type: ignore[return-value]


def _choose_log_ticks(lo: float, hi: float, *, max_ticks: int = 8) -> list[float]:
    dense = [0.02, 0.05, 0.1, 0.2, 0.5, 1, 2, 5, 10, 20, 50, 100, 200, 500, 1000, 2000, 5000, 10000]
    med = [0.05, 0.1, 0.5, 1, 5, 10, 50, 100, 500, 1000, 5000, 10000]
    decades = [0.01, 0.1, 1, 10, 100, 1000, 10000]
    for pool in (dense, med, decades):
        ticks = [float(t) for t in pool if lo <= t <= hi]
        if 2 <= len(ticks) <= max_ticks:
            return ticks
    return [float(t) for t in decades if lo <= t <= hi] or [lo, hi]


# ---------------------------------------------------------------------------
# Artifact loading & generic model extraction
# ---------------------------------------------------------------------------

def _read_json(path: Path) -> Any | None:
    if not path.is_file():
        return None
    try:
        return json.loads(path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError):
        return None


def _extract_before_scores_from_events(events_path: Path) -> dict[str, dict[str, Any]]:
    if not events_path.is_file():
        return {}
    try:
        lines = events_path.read_text(encoding="utf-8", errors="replace").splitlines()
    except OSError:
        return {}
    out: dict[str, dict[str, Any]] = {}
    for line in reversed(lines):
        if not line.strip():
            continue
        try:
            evt = json.loads(line)
        except json.JSONDecodeError:
            continue
        if evt.get("event") == "seam" and (evt.get("data") or {}).get("key") == "verify:accept":
            bs = ((evt.get("data") or {}).get("digest") or {}).get("before_scores")
            if isinstance(bs, dict) and bs:
                return bs
        if (evt.get("kind") or evt.get("event")) == "stage.before_score" and isinstance(evt.get("data"), dict):
            st_key = evt["data"].get("stage")
            if isinstance(st_key, str) and st_key not in out:
                out[st_key] = evt["data"]
    return out


def _replay_charts_from_events(events_path: Path) -> dict[str, Any] | None:
    if not events_path.is_file():
        return None
    try:
        from .dashboard.state import DashboardState
        state = DashboardState()
        for line in events_path.read_text(encoding="utf-8", errors="replace").splitlines():
            line = line.strip()
            if not line:
                continue
            try:
                state.apply(json.loads(line))
            except Exception:  # noqa: BLE001
                continue
        return state.charts()
    except Exception:  # noqa: BLE001
        return None


def _parse_workflow_deliverables(workflow_path: Path) -> tuple[str | None, str | None]:
    """Extract (applied_icm_name, durable_cube_name) from workflow.log if present."""
    if not workflow_path.is_file():
        return None, None
    icm_name: str | None = None
    cube_name: str | None = None
    try:
        lines = workflow_path.read_text(encoding="utf-8", errors="replace").splitlines()
    except OSError:
        return None, None
    fallback_icm: str | None = None
    fallback_cube: str | None = None
    for line in lines:
        m_cube = re.search(r"DesktopLUT now points at ([^\r\n)]+\.cube)", line)
        if m_cube:
            cube_name = Path(m_cube.group(1).strip()).name
        else:
            m_any_cube = re.search(r"([A-Za-z0-9._/\\:-]+\.cube)\b", line)
            if m_any_cube:
                fallback_cube = Path(m_any_cube.group(1).strip()).name
        m_reg = re.search(r"applied-stack registry:.*?\(profile ([^\s,)]+\.icm)", line)
        if m_reg:
            icm_name = m_reg.group(1).strip()
        else:
            m_any_icm = re.search(r"([A-Za-z0-9._/\\:-]+\.icm)\b", line)
            if m_any_icm:
                fallback_icm = Path(m_any_icm.group(1).strip()).name
    return icm_name or fallback_icm, cube_name or fallback_cube


def _normalize_primaries(raw: Any) -> dict[str, tuple[float, float]] | None:
    if not isinstance(raw, dict):
        return None
    if all(k in raw for k in ("R", "G", "B")):
        try:
            pts = {
                ch: (float(raw[ch][0]), float(raw[ch][1]))
                for ch in ("R", "G", "B")
            }
        except (TypeError, ValueError, IndexError):
            return None
    elif all(k in raw for k in ("rx", "ry", "gx", "gy", "bx", "by")):
        try:
            pts = {
                "R": (float(raw["rx"]), float(raw["ry"])),
                "G": (float(raw["gx"]), float(raw["gy"])),
                "B": (float(raw["bx"]), float(raw["by"])),
            }
        except (TypeError, ValueError):
            return None
    else:
        return None
    if any(not (0.0 < x < 1.0 and 0.0 < y < 1.0) for x, y in pts.values()):
        return None
    return pts


def _find_latest_report_artifact(reports_dir: Path, suffix: str) -> Path | None:
    if not reports_dir.is_dir():
        return None
    matches = sorted(reports_dir.glob(f"verification_*{suffix}"))
    return matches[-1] if matches else None


def _sanitize_filename(s: str) -> str:
    cleaned = re.sub(r"[^A-Za-z0-9._-]+", "_", s.strip())
    return re.sub(r"_+", "_", cleaned).strip("_") or "Display"


def extract_report_model(
    run_dir: Path | str,
    *,
    report_json: Path | str | None = None,
) -> dict[str, Any]:
    """Load a DLC run directory (or deliverable folder) into a normalized report dict."""
    root = Path(run_dir)
    if not root.exists():
        raise FileNotFoundError(f"Run directory does not exist: {root}")
    if root.is_file():
        if root.name == "report.json":
            report_json = root
            root = root.parent
        else:
            raise ValueError(f"Expected a run directory, got file: {root}")

    dlc_state = _read_json(root / "dlc_state.json") or {}
    raw_calib = dlc_state.get("calib") if isinstance(dlc_state.get("calib"), dict) else {}
    stages = (
        raw_calib.get("stages")
        if isinstance(raw_calib.get("stages"), dict) and raw_calib.get("stages")
        else (dlc_state.get("stages") if isinstance(dlc_state.get("stages"), dict) else {})
    )

    def stage_digest(key: str) -> dict[str, Any]:
        st = stages.get(key)
        if not isinstance(st, dict):
            return {}
        dig = st.get("digest") if isinstance(st.get("digest"), dict) else {}
        dat = st.get("data") if isinstance(st.get("data"), dict) else {}
        return {**dat, **dig} if (dig or dat) else {}

    def stage_data(key: str) -> dict[str, Any]:
        st = stages.get(key)
        if not isinstance(st, dict):
            return {}
        dat = st.get("data") if isinstance(st.get("data"), dict) else {}
        dig = st.get("digest") if isinstance(st.get("digest"), dict) else {}
        return {**dig, **dat} if (dat or dig) else {}

    calib = raw_calib if raw_calib else stage_data("calibrate")

    rep_path: Path | None = Path(report_json) if report_json else None
    if rep_path is None:
        rep_stage_path = stage_data("report").get("report_path") or stage_digest("report").get("report")
        for cand in (
            root / "report.json",
            root / "reports" / "report.json",
            Path(rep_stage_path) if rep_stage_path else None,
        ):
            if cand and cand.is_file():
                rep_path = cand
                break
    report = _read_json(rep_path) if rep_path else None
    if not isinstance(report, dict):
        report = {}

    # If pointed at a results/ folder whose report.json references a source_run or cube_path in runs/, resolve it
    source_run_dir = root
    if not dlc_state:
        lut3d_cube = ((report.get("lut3d") or {}).get("cube_path") if isinstance(report.get("lut3d"), dict) else None)
        rep_run_dir = report.get("run_dir")
        for cand_dir in (
            Path(rep_run_dir) if rep_run_dir else None,
            Path(lut3d_cube).parent.parent if lut3d_cube else None,
        ):
            if cand_dir and (cand_dir / "dlc_state.json").is_file():
                source_run_dir = cand_dir
                dlc_state = _read_json(source_run_dir / "dlc_state.json") or {}
                raw_calib = dlc_state.get("calib") if isinstance(dlc_state.get("calib"), dict) else {}
                stages = (
                    raw_calib.get("stages")
                    if isinstance(raw_calib.get("stages"), dict) and raw_calib.get("stages")
                    else (dlc_state.get("stages") if isinstance(dlc_state.get("stages"), dict) else {})
                )
                calib = raw_calib if raw_calib else stage_data("calibrate")
                break

    live_state = _read_json(source_run_dir / "live" / "state.json") or {}
    header = live_state.get("header") if isinstance(live_state.get("header"), dict) else {}
    charts = _read_json(source_run_dir / "live" / "charts.json")
    if not isinstance(charts, dict):
        charts = _replay_charts_from_events(source_run_dir / "events.jsonl") or {}
    manifest = _read_json(source_run_dir / "manifest.json") or {}
    preflight = stage_digest("preflight")
    mhc_digest = (
        (report.get("mhc") if isinstance(report.get("mhc"), dict) else None)
        or (calib.get("mhc_digest") if isinstance(calib.get("mhc_digest"), dict) else None)
        or stage_digest("build-install-mhc")
        or stage_digest("install-mhc")
        or {}
    )
    mhc_params = dlc_state.get("mhc_params") if isinstance(dlc_state.get("mhc_params"), dict) else {}

    # Verification block: orchestrator report.json -> dlc_state verify digest -> stages/report.py after -> verification_*_metrics.json
    ver: dict[str, Any] = {}
    if isinstance(report.get("verification"), dict) and report["verification"]:
        ver = dict(report["verification"])
    elif stage_digest("verify"):
        ver = dict(stage_digest("verify"))
    elif isinstance(report.get("after"), dict) and report["after"]:
        ver = dict(report["after"])
    else:
        metrics_file = _find_latest_report_artifact(source_run_dir / "reports", "_metrics.json")
        loaded_m = _read_json(metrics_file) if metrics_file else None
        if isinstance(loaded_m, dict):
            ver = dict(loaded_m)

    patch_metrics_path = _find_latest_report_artifact(source_run_dir / "reports", "_patch_metrics.json")
    raw_patch_metrics = _read_json(patch_metrics_path) if patch_metrics_path else None
    patch_metrics: list[dict[str, Any]] = []
    if isinstance(raw_patch_metrics, list):
        patch_metrics = [r for r in raw_patch_metrics if isinstance(r, dict)]
    elif isinstance(raw_patch_metrics, dict) and isinstance(raw_patch_metrics.get("patches"), list):
        patch_metrics = [r for r in raw_patch_metrics["patches"] if isinstance(r, dict)]

    if not ver and not patch_metrics and not (charts.get("cie") or {}).get("points"):
        raise ValueError(
            f"No verification results found in {root} "
            "(expected dlc_state.json verify stage, report.json, or verification_*_metrics.json)"
        )

    # Mode & metric
    raw_mode = str(
        report.get("content_mode")
        or report.get("mode")
        or header.get("content_mode")
        or header.get("mode")
        or dlc_state.get("mode")
        or manifest.get("mode")
        or ("HDR" if ver.get("metric") == "dE_ITP" else "SDR")
    ).upper()
    is_hdr = raw_mode == "HDR" or ver.get("metric") == "dE_ITP" or bool(header.get("is_hdr"))
    mode = "HDR" if is_hdr else "SDR"
    metric = "ΔE ITP" if is_hdr else "ΔE2000"

    # Display, date, monitor
    pf_disp = preflight.get("display")
    pf_disp_name = pf_disp.get("name") if isinstance(pf_disp, dict) else pf_disp
    display = str(
        report.get("display")
        or report.get("display_name")
        or header.get("display")
        or pf_disp_name
        or manifest.get("display")
        or "Display"
    ).strip()
    monitor = report.get("monitor")
    if monitor is None:
        monitor = header.get("monitor", dlc_state.get("monitor", preflight.get("monitor")))

    date_str = str(report.get("date") or "").strip()
    if not date_str:
        for iso_cand in (manifest.get("created"), report.get("timestamp"), dlc_state.get("started_at")):
            s_iso = str(iso_cand or "")
            if len(s_iso) >= 10 and s_iso[4] == "-" and s_iso[7] == "-":
                date_str = s_iso[:10]
                break
        if not date_str:
            m_date = re.match(r"^(\d{4})(\d{2})(\d{2})_", source_run_dir.name)
            date_str = f"{m_date.group(1)}-{m_date.group(2)}-{m_date.group(3)}" if m_date else "—"

    # Target white
    white_xy: tuple[float, float] = (0.3127, 0.3290)
    wp_block = (
        report.get("whitepoint")
        or report.get("white_point")
        or stage_digest("whitepoint")
        or header.get("white")
        or calib.get("white")
        or dlc_state.get("white_point")
        or {}
    )
    if isinstance(wp_block, dict):
        wxy = wp_block.get("white_xy") or wp_block.get("xy")
        if isinstance(wxy, (list, tuple)) and len(wxy) >= 2 and _num(wxy[0]) and _num(wxy[1]):
            white_xy = (float(wxy[0]), float(wxy[1]))
    elif isinstance(wp_block, (list, tuple)) and len(wp_block) >= 2 and _num(wp_block[0]) and _num(wp_block[1]):
        white_xy = (float(wp_block[0]), float(wp_block[1]))
    elif isinstance(ver.get("target_white_xy"), (list, tuple)) and len(ver["target_white_xy"]) >= 2:
        white_xy = (float(ver["target_white_xy"][0]), float(ver["target_white_xy"][1]))

    is_d65 = math.hypot(white_xy[0] - 0.3127, white_xy[1] - 0.3290) < 0.0012
    target_cct = 6504.0 if is_d65 else (_cct_mccamy(*white_xy) or 6504.0)
    if is_d65:
        white_label = "D65"
    else:
        white_label = f"({white_xy[0]:.4f}, {white_xy[1]:.4f}) · ~{int(round(target_cct))} K"

    # Colorspace, transfer & luminance
    colorspace_raw = str(
        header.get("colorspace")
        or report.get("target_colorspace")
        or report.get("colorspace")
        or dlc_state.get("colorspace")
        or (preflight.get("gamut") or {}).get("colorspace")
        or ("Rec.2020" if is_hdr else "Rec.709")
    ).strip()
    if colorspace_raw.lower() in ("rec.709", "rec709", "srgb", "bt.709"):
        colorspace_label = "Rec.709 / sRGB"
        target_cs_key = "Rec.709"
    elif colorspace_raw.lower() in ("display p3", "dci-p3", "p3", "p3-d65"):
        colorspace_label = "DCI-P3"
        target_cs_key = "Display P3"
    elif colorspace_raw.lower() in ("rec.2020", "rec2020", "bt.2020"):
        colorspace_label = "Rec.2020"
        target_cs_key = "Rec.2020"
    else:
        colorspace_label = colorspace_raw
        target_cs_key = "Rec.2020" if is_hdr else "Rec.709"

    gamma_val = (
        _num(header.get("gamma"))
        or _num(report.get("gamma"))
        or _num(dlc_state.get("gamma"))
        or _num(mhc_params.get("target_gamma"))
        or 2.2
    )
    transfer_raw = str(
        header.get("transfer")
        or report.get("transfer")
        or dlc_state.get("transfer")
        or ("pq" if is_hdr else "power")
    ).lower()
    if is_hdr or transfer_raw == "pq":
        transfer_label = "PQ (ST.2084)"
        transfer_short = "PQ ST.2084"
    elif "1886" in transfer_raw:
        transfer_label = "BT.1886"
        transfer_short = "BT.1886"
    elif transfer_raw == "srgb":
        transfer_label = "sRGB"
        transfer_short = "sRGB"
    else:
        transfer_label = f"γ{gamma_val:g}"
        transfer_short = f"γ{gamma_val:g}"

    # Calibrated & native peak / white luminance
    peak_chroma = mhc_digest.get("peak_chroma") if isinstance(mhc_digest.get("peak_chroma"), dict) else (
        mhc_params.get("peak_chroma") if isinstance(mhc_params.get("peak_chroma"), dict) else {}
    )
    hdr_target = calib.get("hdr_target") if isinstance(calib.get("hdr_target"), dict) else {}
    sdr_white_blk = (
        ver.get("sdr_white")
        or mhc_params.get("sdr_white")
        or mhc_digest.get("white_reach_after_raw")
        or {}
    )
    if not isinstance(sdr_white_blk, dict):
        sdr_white_blk = {}

    if is_hdr:
        calibrated_peak = (
            _num(hdr_target.get("peak_nits"))
            or _num(peak_chroma.get("cap_nits"))
            or _num(peak_chroma.get("cube_peak_nits"))
            or _num(header.get("luminance"))
            or _num(((charts.get("practical") or {}).get("limits") or {}).get("target_peak"))
            or _num(mhc_params.get("target_luminance"))
        )
        native_peak = (
            _num(peak_chroma.get("resolved_peak_nits"))
            or _num(peak_chroma.get("full_drive_white_nits"))
            or _num(peak_chroma.get("native_peak_nits"))
            or _num((mhc_digest.get("sanity") or {}).get("reference_white_nits"))
        )
        nominal_lum = None
    else:
        calibrated_peak = (
            _num(sdr_white_blk.get("white_nits"))
            or _num(sdr_white_blk.get("delivered_white_nits"))
            or _num(header.get("luminance"))
            or _num(((charts.get("practical") or {}).get("limits") or {}).get("target_peak"))
            or _num(mhc_params.get("target_luminance"))
            or _num(report.get("target_luminance"))
        )
        native_peak = _num((mhc_digest.get("dark_floor") or {}).get("ref_nits"))
        nominal_lum = _num(header.get("luminance_nominal")) or _num((mhc_digest.get("sanity") or {}).get("reference_white_nits"))

    if calibrated_peak is None and patch_metrics:
        ys = [float(r["target_xyz"][1]) for r in patch_metrics if isinstance(r.get("target_xyz"), list) and len(r["target_xyz"]) >= 2]
        if ys:
            calibrated_peak = max(ys)

    peak_str = f"{_fmt_nits(calibrated_peak)} nit{' peak' if is_hdr else 's'}" if calibrated_peak else mode
    target_label = f"{colorspace_label} · {transfer_label} · {white_label} · {peak_str}"

    # Instrument / correction & measurement conditions
    corr_file = (
        header.get("ccmx")
        or header.get("ccss")
        or ((preflight.get("correction_resolution") or {}).get("file"))
        or ((preflight.get("correction") or {}).get("file"))
    )
    if corr_file:
        corr_name = Path(str(corr_file)).name
        corr_kind = "CCMX" if corr_name.lower().endswith(".ccmx") else ("CCSS" if corr_name.lower().endswith(".ccss") else "Correction")
        corr_made = (preflight.get("correction") or {}).get("made")
        if "i1display" in corr_name.lower():
            meter_label = f"i1Display3 + {corr_made + ' ' if corr_made else ''}{corr_kind}"
        else:
            meter_label = f"{_ellipsize(Path(corr_name).stem, 28)} ({corr_kind})"
    else:
        meter_label = "Colorimeter (uncorrected)"

    bits = (
        _num((calib.get("output_depth") or {}).get("bits"))
        or _num(header.get("bit_depth"))
        or _num(dlc_state.get("bit_depth"))
        or _num((preflight.get("link_depth") or {}).get("link_bpc"))
    )
    win_area = _num((calib.get("patch_window_size") or {}).get("area_pct"))
    cond_parts: list[str] = []
    if bits:
        cond_parts.append(f"{int(round(bits))}-bit")
    if win_area is not None:
        if win_area >= 98.5:
            cond_parts.append("Full-field")
        else:
            cond_parts.append(f"{win_area:g}% window")
    refresh_hz = _num((calib.get("display_refresh") or {}).get("hz")) or _num((calib.get("display_refresh") or {}).get("rate_hz"))
    if refresh_hz:
        cond_parts.append(f"{refresh_hz:g} Hz")
    condition_label = " ".join(cond_parts)

    # Fold per-signal verification patch metrics if available
    per_sig_rows: list[dict[str, Any]] = []
    if patch_metrics:
        by_sig: dict[tuple[float, ...], list[dict[str, Any]]] = {}
        for row in patch_metrics:
            rgb = row.get("rgb")
            mxyz = row.get("measured_xyz")
            txyz = row.get("target_xyz")
            de = _num(row.get("de2000"))
            if not (isinstance(rgb, list) and len(rgb) >= 3 and isinstance(mxyz, list) and len(mxyz) >= 3 and isinstance(txyz, list) and len(txyz) >= 3 and de is not None):
                continue
            key = (round(float(rgb[0]), 5), round(float(rgb[1]), 5), round(float(rgb[2]), 5))
            by_sig.setdefault(key, []).append(row)
        for sig_key, rows in by_sig.items():
            mxyz_mean = [float(np.mean([float(r["measured_xyz"][c]) for r in rows])) for c in range(3)]
            txyz_mean = [float(np.mean([float(r["target_xyz"][c]) for r in rows])) for c in range(3)]
            de_mean = float(np.mean([float(r["de2000"]) for r in rows]))
            clamped = any(bool(r.get("gamut_clamped")) for r in rows)
            is_gray = all(bool(r.get("grayscale")) for r in rows) or (max(sig_key) - min(sig_key) < 1e-4)
            m_xy = _xyz_to_xy(mxyz_mean)
            t_xy = _xyz_to_xy(txyz_mean)
            per_sig_rows.append({
                "sig": list(sig_key),
                "measured_xyz": mxyz_mean,
                "target_xyz": txyz_mean,
                "Y": mxyz_mean[1],
                "tY": txyz_mean[1],
                "x": m_xy[0] if m_xy else None,
                "y": m_xy[1] if m_xy else None,
                "tx": t_xy[0] if t_xy else None,
                "ty": t_xy[1] if t_xy else None,
                "de": de_mean,
                "clamped": clamped,
                "grayscale": is_gray,
            })

    # Quality targets & scored verification metrics
    default_targets = (
        {"avg_de2000": 3.0, "p95_de2000": 6.0, "max_de2000": 10.0, "white_de2000": 4.0}
        if is_hdr else
        {"avg_de2000": 1.5, "p95_de2000": 3.0, "max_de2000": 5.0, "white_de2000": 2.0}
    )
    raw_targets = ver.get("quality_targets") if isinstance(ver.get("quality_targets"), dict) else {}
    quality_targets = {
        k: float(_num(raw_targets.get(k)) or default_targets[k])
        for k in ("avg_de2000", "p95_de2000", "max_de2000", "white_de2000")
    }

    gate = ver.get("gate") if isinstance(ver.get("gate"), dict) else {}
    gate_checks = gate.get("checks") if isinstance(gate.get("checks"), dict) else {}
    gate_scored = gate.get("scored") if isinstance(gate.get("scored"), dict) else {}
    prac = ver.get("practical") if isinstance(ver.get("practical"), dict) else {}
    prac_ps = prac.get("per_signal") if isinstance(prac.get("per_signal"), dict) else {}
    prac_core = (prac_ps.get("core") if isinstance(prac_ps.get("core"), dict) else None) or (
        prac.get("core") if isinstance(prac.get("core"), dict) else {}
    )

    in_gamut_sigs = [r for r in per_sig_rows if not r["clamped"]]
    clamped_sigs = [r for r in per_sig_rows if r["clamped"]]
    in_gamut_n = len(in_gamut_sigs)
    in_gamut_avg = float(np.mean([r["de"] for r in in_gamut_sigs])) if in_gamut_sigs else None

    core_avg = (
        _num(gate_scored.get("core_avg"))
        or _num(prac_core.get("avg"))
        or (_num(float(np.mean([r["de"] for r in in_gamut_sigs]))) if in_gamut_sigs else None)
        or _num(ver.get("per_signal_avg"))
        or _num(ver.get("avg_de2000"))
    )
    core_p95 = (
        _num(gate_scored.get("core_p95"))
        or _num(prac_core.get("p95"))
        or (_num(float(np.percentile([r["de"] for r in in_gamut_sigs], 95))) if in_gamut_sigs else None)
        or _num(ver.get("per_signal_p95"))
        or _num(ver.get("p95_de2000"))
    )
    core_max = (
        _num(gate_scored.get("core_max"))
        or _num(prac_core.get("max"))
        or (_num(float(np.max([r["de"] for r in in_gamut_sigs]))) if in_gamut_sigs else None)
        or _num(ver.get("per_signal_max"))
        or _num(ver.get("max_de2000"))
    )
    core_n = int(
        _num(gate_scored.get("core_n"))
        or _num(prac_core.get("n"))
        or (len(in_gamut_sigs) if in_gamut_sigs else 0)
        or _num(ver.get("n_signals"))
        or _num(ver.get("patch_count"))
        or 0
    )
    white_de = _num(gate_scored.get("white"))
    if white_de is None:
        white_de = _num(ver.get("white_de2000"))
    grayscale_de = _num(ver.get("grayscale_avg_de2000"))
    if grayscale_de is None and per_sig_rows:
        g_des = [r["de"] for r in per_sig_rows if r["grayscale"] and not r["clamped"]]
        if g_des:
            grayscale_de = float(np.mean(g_des))
    tube_avg = _num(gate_scored.get("tube_avg")) or _num(((prac_ps.get("tube") or prac.get("tube") or {})).get("avg"))
    n_signals = int(_num(gate_scored.get("n_signals")) or _num(ver.get("n_signals")) or len(per_sig_rows) or core_n)
    n_reads = int(_num(gate_scored.get("n_reads")) or _num(ver.get("n_reads")) or _num(ver.get("patch_count")) or len(patch_metrics) or n_signals)

    # Held-out validation
    ho_block = (
        (ver.get("held_out") if isinstance(ver.get("held_out"), dict) else None)
        or (prac.get("held_out") if isinstance(prac.get("held_out"), dict) else None)
        or {}
    )
    if not ho_block:
        ho_file = _find_latest_report_artifact(source_run_dir / "reports", "_held_out.json")
        loaded_ho = _read_json(ho_file) if ho_file else None
        if isinstance(loaded_ho, dict):
            ho_block = loaded_ho

    ho_available = bool(
        ho_block.get("available")
        and isinstance(ho_block.get("held_out"), dict)
        and (_num((ho_block.get("held_out") or {}).get("n")) or 0) > 0
    )

    # Gate badge & per-metric pass checks
    if gate_checks:
        total_g = len(gate_checks)
        passed_g = sum(1 for v in gate_checks.values() if bool(v))
        gate_passed = passed_g == total_g and bool(ver.get("within_quality", True))
        gate_badge = f"{passed_g} / {total_g} GATES PASSED" if gate_passed else f"{passed_g} / {total_g} GATES"
    else:
        checks_fallback = [
            core_avg is not None and core_avg <= quality_targets["avg_de2000"],
            core_p95 is not None and core_p95 <= quality_targets["p95_de2000"],
            core_max is not None and core_max <= quality_targets["max_de2000"],
            white_de is None or white_de <= quality_targets["white_de2000"],
        ]
        gate_passed = bool(ver.get("within_quality", all(checks_fallback)))
        gate_badge = "TARGETS MET" if gate_passed else "NEEDS REVIEW"

    # Before scores (raw -> post-mhc)
    before_scores: dict[str, dict[str, float]] = {}
    stage_scores = calib.get("stage_scores") if isinstance(calib.get("stage_scores"), dict) else {}
    evt_before = _extract_before_scores_from_events(source_run_dir / "events.jsonl")
    for sk in ("raw", "post-mhc"):
        src = stage_scores.get(sk) or evt_before.get(sk)
        if isinstance(src, dict) and _num(src.get("avg")) is not None:
            # Guard against cross-metric contamination
            s_metric = src.get("metric")
            if s_metric and ((is_hdr and s_metric != "dE_ITP") or (not is_hdr and s_metric == "dE_ITP")):
                continue
            before_scores[sk] = {
                "avg": float(_num(src.get("avg")) or 0.0),
                "p95": float(_num(src.get("p95")) or _num(src.get("avg")) or 0.0),
                "max": float(_num(src.get("max")) or 0.0),
                "white": float(_num(src.get("white")) or 0.0),
            }
    if "raw" not in before_scores and isinstance(report.get("before"), dict):
        b_rep = report["before"]
        b_metric = b_rep.get("metric")
        if _num(b_rep.get("avg_de2000")) is not None and (
            not b_metric or (is_hdr and b_metric == "dE_ITP") or (not is_hdr and b_metric != "dE_ITP")
        ):
            before_scores["raw"] = {
                "avg": float(b_rep["avg_de2000"]),
                "p95": float(_num(b_rep.get("p95_de2000")) or float(b_rep["avg_de2000"])),
                "max": float(_num(b_rep.get("max_de2000")) or 0.0),
                "white": float(_num(b_rep.get("white_de2000")) or 0.0),
            }

    # Luminance bands (prefer gamut-aware in-gamut signals from patch_metrics, fallback to verification bands)
    band_defs = HDR_BANDS if is_hdr else SDR_BANDS
    shares = SURVEY_SHARE["hdr" if is_hdr else "sdr"]
    band_name_map = {
        "<1": "Near-Black\n<1 nit",
        "1-10": "Shadows\n1–10 nit",
        "10-100": "Midtones\n10–100 nit",
        "100-203": "Diffuse White\n100–203 nit" if is_hdr else "Bright\n>100 nit",
        ">100": "Bright\n>100 nit",
        ">203": "Highlights\n>203 nit",
    }
    bands_out: list[dict[str, Any]] = []
    clamped_count = len(clamped_sigs)
    clamped_avg = float(np.mean([r["de"] for r in clamped_sigs])) if clamped_sigs else None

    if in_gamut_sigs:
        for (b_key, b_lo, b_hi), share in zip(band_defs, shares, strict=True):
            vals = [r["de"] for r in in_gamut_sigs if b_lo <= r["tY"] < b_hi]
            if vals:
                bands_out.append({
                    "key": b_key,
                    "label": band_name_map.get(b_key, b_key),
                    "share_pct": int(round(share * 100.0)),
                    "n": len(vals),
                    "avg": float(np.mean(vals)),
                    "p95": float(np.percentile(vals, 95)),
                    "max": float(np.max(vals)),
                    "in_gamut_only": True,
                })
    else:
        fb_bands = (prac_ps.get("bands") if isinstance(prac_ps.get("bands"), dict) else None) or (
            prac.get("bands") if isinstance(prac.get("bands"), dict) else {}
        )
        # Note: report.json SDR sometimes names the top band "100-203" even for SDR
        for (b_key, _, _), share in zip(band_defs, shares, strict=True):
            bd = fb_bands.get(b_key)
            if not bd and b_key == ">100":
                bd = fb_bands.get("100-203") or fb_bands.get(">203")
            if isinstance(bd, dict) and (_num(bd.get("n")) or 0) > 0 and _num(bd.get("avg")) is not None:
                bands_out.append({
                    "key": b_key,
                    "label": band_name_map.get(b_key, b_key),
                    "share_pct": int(round(share * 100.0)),
                    "n": int(bd["n"]),
                    "avg": float(bd["avg"]),
                    "p95": float(_num(bd.get("p95")) or float(bd["avg"])),
                    "max": float(_num(bd.get("max")) or _num(bd.get("p95")) or float(bd["avg"])),
                    "in_gamut_only": False,
                })

    # Native primaries & gamut coverage
    native_primaries = (
        _normalize_primaries((preflight.get("gamut") or {}).get("native_primaries"))
        or _normalize_primaries(mhc_params.get("measured_primaries"))
        or _normalize_primaries(mhc_params.get("primaries"))
        or _normalize_primaries(mhc_digest.get("primaries"))
        or _normalize_primaries(report.get("measured_primaries"))
    )
    gamut_info: dict[str, Any] = {"present": False}
    if native_primaries:
        nat_tri = [native_primaries["R"], native_primaries["G"], native_primaries["B"]]
        cov_709 = coverage_uv(nat_tri, list(STANDARD_PRIMARIES["Rec.709"].values()))
        cov_p3 = coverage_uv(nat_tri, list(STANDARD_PRIMARIES["Display P3"].values()))
        cov_2020 = coverage_uv(nat_tri, list(STANDARD_PRIMARIES["Rec.2020"].values()))
        tgt_prims = target_primaries(target_cs_key) or STANDARD_PRIMARIES["Rec.709"]
        xy_cov = gamut_coverage(native_primaries, tgt_prims)
        gamut_info = {
            "present": True,
            "native": native_primaries,
            "cov_709_uv": cov_709,
            "cov_p3_uv": cov_p3,
            "cov_2020_uv": cov_2020,
            "target_cs": target_cs_key,
            "xy_cov": xy_cov,
        }

    # Deliverables & viewing layers
    wf_icm, wf_cube = _parse_workflow_deliverables(source_run_dir / "workflow.log")
    deliv = report.get("deliverables") if isinstance(report.get("deliverables"), dict) else {}
    mhc_profile = (
        deliv.get("profile_name")
        or wf_icm
        or stage_data("build-install-mhc").get("profile_name")
        or stage_data("install-mhc").get("profile_name")
        or mhc_digest.get("profile_name")
    )
    if not mhc_profile and (mhc_digest.get("verified") or stage_data("build-install-mhc").get("verified")):
        mhc_profile = f"Installed ({mode} scanout MHC2)"

    cube_path_raw = (
        deliv.get("cube")
        or wf_cube
        or stage_data("build-install-3dlut").get("cube_path")
        or stage_data("reapply-3dlut").get("cube_path")
        or ((report.get("lut3d") or {}).get("cube_path") if isinstance(report.get("lut3d"), dict) else None)
    )
    if not cube_path_raw:
        gen_cubes = sorted((source_run_dir / "generated").glob("final_*.cube")) if (source_run_dir / "generated").is_dir() else []
        if gen_cubes:
            cube_path_raw = str(gen_cubes[-1])
    cube_name = Path(str(cube_path_raw)).name if cube_path_raw else "None (MHC-only)"

    vl = calib.get("viewing_layers") if isinstance(calib.get("viewing_layers"), dict) else {}
    vl_before = vl.get("before") if isinstance(vl.get("before"), dict) else {}
    active_layers = [_LAYER_DISPLAY_NAMES.get(k, k) for k, on in vl_before.items() if bool(on)]
    # Also check desktoplut_backup.json for refresh_trim if enabled for this display/mode
    backup = _read_json(source_run_dir / "desktoplut_backup.json")
    if isinstance(backup, dict) and is_hdr:
        rt = backup.get("refresh_trim")
        if isinstance(rt, dict):
            mon_key = f"{monitor}:HDR" if monitor is not None else "0:HDR"
            rt_entry = rt.get(mon_key) if isinstance(rt.get(mon_key), dict) else rt
            if rt_entry.get("enabled") and "Refresh Trim" not in active_layers:
                active_layers.append("Refresh Trim")
    layers_label = ", ".join(active_layers) if active_layers else "None active"

    # Grayscale & tone points (Page 2)
    raw_grays = charts.get("grayscale") if isinstance(charts.get("grayscale"), list) else []
    g_ver = [
        p for p in raw_grays
        if isinstance(p, dict)
        and (p.get("origin") in ("measure:verify", None) or not any(q.get("origin") == "measure:verify" for q in raw_grays if isinstance(q, dict)))
        and (_num(p.get("Y")) or 0.0) > 0.0
    ]
    g_ver.sort(key=lambda p: float(p["Y"]))

    stages_tone: dict[str, list[dict[str, Any]]] = {}
    for entry in (charts.get("stages_tone") or []):
        if isinstance(entry, dict) and isinstance(entry.get("stage"), str) and isinstance(entry.get("points"), list):
            stages_tone[entry["stage"]] = [pt for pt in entry["points"] if isinstance(pt, dict)]

    raw_tone = sorted(
        [p for p in stages_tone.get("measure:raw", []) if (_num(p.get("Y")) or 0.0) >= 0.03 and _num(p.get("dY")) is not None],
        key=lambda p: float(p["Y"]),
    )
    ver_tone = sorted(
        [p for p in stages_tone.get("measure:verify", []) if (_num(p.get("Y")) or 0.0) >= 0.03 and _num(p.get("dY")) is not None],
        key=lambda p: float(p["Y"]),
    )

    # Synthesize grayscale & tone curves from patch_metrics if charts.json was absent
    if not g_ver and per_sig_rows:
        for r in sorted([x for x in per_sig_rows if x["grayscale"] and x["Y"] > 0.0], key=lambda x: x["Y"]):
            y_val = float(r["Y"])
            ty_val = float(r["tY"])
            dy_pct = 100.0 * (y_val - ty_val) / ty_val if ty_val > 1e-6 else None
            bal = _xyz_rgb_balance_pct(r["measured_xyz"], white_xy)
            cct_val = _cct_mccamy(r["x"], r["y"]) if (r["x"] is not None and r["y"] is not None) else None
            g_ver.append({
                "signal": float(np.mean(r["sig"])),
                "Y": y_val,
                "tY": ty_val if ty_val > 0 else None,
                "dY": dy_pct,
                "jnd": jnd_luminance_pct(max(ty_val, y_val)),
                "r": bal[0] if bal else None,
                "g": bal[1] if bal else None,
                "b": bal[2] if bal else None,
                "cct": cct_val,
                "de": r["de"],
            })
    # Ensure every g_ver point has a jnd & dY fallback if tY is present
    for p in g_ver:
        y_val = _num(p.get("Y"))
        ty_val = _num(p.get("tY"))
        if p.get("jnd") is None and (ty_val or y_val):
            p["jnd"] = jnd_luminance_pct(float(ty_val or y_val))
        if p.get("dY") is None and y_val is not None and ty_val and ty_val > 1e-6:
            p["dY"] = 100.0 * (y_val - ty_val) / ty_val

    if not ver_tone and g_ver:
        ver_tone = [
            {"Y": float(p["Y"]), "tY": _num(p.get("tY")), "dY": float(p["dY"])}
            for p in g_ver
            if _num(p.get("Y")) is not None and _num(p.get("dY")) is not None
        ]

    # CIE chromaticity points & Hue families (Page 3)
    # Prefer gamut-aware per_sig_rows when available so HDR reflects reachable gamut targets accurately.
    cie_points: list[dict[str, Any]] = []
    if per_sig_rows:
        for r in per_sig_rows:
            if r["x"] is not None and r["y"] is not None and r["tx"] is not None and r["ty"] is not None:
                cie_points.append({
                    "x": r["x"],
                    "y": r["y"],
                    "tx": r["tx"],
                    "ty": r["ty"],
                    "de": r["de"],
                    "sig": r["sig"],
                    "clamped": r["clamped"],
                })
    else:
        raw_cie = ((charts.get("cie") or {}).get("points")) if isinstance(charts.get("cie"), dict) else []
        if isinstance(raw_cie, list):
            has_ver_origin = any(isinstance(p, dict) and p.get("origin") == "measure:verify" for p in raw_cie)
            for p in raw_cie:
                if not isinstance(p, dict):
                    continue
                if has_ver_origin and p.get("origin") != "measure:verify":
                    continue
                if _num(p.get("x")) is not None and _num(p.get("y")) is not None and _num(p.get("tx")) is not None and _num(p.get("ty")) is not None and _num(p.get("de")) is not None:
                    cie_points.append({
                        "x": float(p["x"]),
                        "y": float(p["y"]),
                        "tx": float(p["tx"]),
                        "ty": float(p["ty"]),
                        "de": float(p["de"]),
                        "sig": p.get("sig"),
                        "clamped": p.get("zone") == "clamped",
                    })

    hue_buckets: list[list[float]] = [[] for _ in FAMILIES]
    for p in cie_points:
        if p.get("clamped"):
            continue
        f_idx = family_of(p.get("sig"))
        if f_idx is not None:
            hue_buckets[f_idx].append(float(p["de"]))
    # If all chromatic patches were marked clamped (unusual narrow-gamut edge case), include all chromatic patches
    if not any(hue_buckets):
        for p in cie_points:
            f_idx = family_of(p.get("sig"))
            if f_idx is not None:
                hue_buckets[f_idx].append(float(p["de"]))

    hue_families: list[dict[str, Any]] = []
    for idx, (_, fam_name) in enumerate(FAMILIES):
        vals = hue_buckets[idx]
        hue_families.append({
            "name": fam_name.capitalize(),
            "n": len(vals),
            "avg": float(np.mean(vals)) if vals else 0.0,
            "p95": float(np.percentile(vals, 95)) if vals else 0.0,
            "max": float(np.max(vals)) if vals else 0.0,
        })

    return {
        "source_run_dir": str(source_run_dir),
        "run_name": source_run_dir.name,
        "display": display,
        "monitor": monitor,
        "mode": mode,
        "is_hdr": is_hdr,
        "metric": metric,
        "date": date_str,
        "target_label": target_label,
        "colorspace_label": colorspace_label,
        "target_cs_key": target_cs_key,
        "transfer_label": transfer_label,
        "transfer_short": transfer_short,
        "gamma": gamma_val,
        "white_xy": white_xy,
        "white_label": white_label,
        "target_cct": target_cct,
        "calibrated_peak": calibrated_peak,
        "native_peak": native_peak,
        "nominal_lum": nominal_lum,
        "meter_label": meter_label,
        "condition_label": condition_label,
        "gate_passed": gate_passed,
        "gate_badge": gate_badge,
        "gate_checks": gate_checks,
        "quality_targets": quality_targets,
        "scored": {
            "core_avg": core_avg,
            "core_p95": core_p95,
            "core_max": core_max,
            "core_n": core_n,
            "in_gamut_n": in_gamut_n,
            "in_gamut_avg": in_gamut_avg,
            "white": white_de,
            "grayscale": grayscale_de,
            "tube_avg": tube_avg,
            "n_signals": n_signals,
            "n_reads": n_reads,
        },
        "before_scores": before_scores,
        "bands": bands_out,
        "clamped_count": clamped_count,
        "clamped_avg": clamped_avg,
        "gamut": gamut_info,
        "deliverables": {
            "mhc_profile": str(mhc_profile) if mhc_profile else "None",
            "cube_name": cube_name,
            "layers_label": layers_label,
        },
        "grayscale": g_ver,
        "raw_tone": raw_tone,
        "ver_tone": ver_tone,
        "cie_points": cie_points,
        "hue_families": hue_families,
        "held_out": ho_block,
        "held_out_available": ho_available,
    }


# ---------------------------------------------------------------------------
# Matplotlib drawing helpers
# ---------------------------------------------------------------------------

def _draw_header(fig: Any, title: str, subtitle: str, badge_text: str, badge_ok: bool, page_str: str) -> None:
    from matplotlib.patches import FancyBboxPatch

    banner = FancyBboxPatch(
        (0.0, 0.905), 1.0, 0.095,
        boxstyle="square,pad=0", facecolor=HEADER_BG, edgecolor="none",
        transform=fig.transFigure, zorder=10,
    )
    fig.patches.append(banner)

    title_fs = 15.0 if len(title) <= 56 else (13.5 if len(title) <= 68 else 12.0)
    fig.text(0.032, 0.960, _ellipsize(title, 78), color="#FFFFFF", fontsize=title_fs,
             fontweight="bold", va="center", zorder=11)
    fig.text(0.032, 0.926, _ellipsize(subtitle, 144), color="#CBD5E1", fontsize=8.5,
             va="center", zorder=11)

    badge_col = GREEN if badge_ok else AMBER
    badge = FancyBboxPatch(
        (0.758, 0.934), 0.148, 0.042,
        boxstyle="round,pad=0.003,rounding_size=0.011",
        facecolor=badge_col, edgecolor="none",
        transform=fig.transFigure, zorder=11,
    )
    fig.patches.append(badge)
    fig.text(0.832, 0.955, _ellipsize(badge_text, 22), color="#FFFFFF", fontsize=8.5,
             fontweight="bold", ha="center", va="center", zorder=12)
    fig.text(0.968, 0.955, page_str, color="#94A3B8", fontsize=8.8,
             ha="right", va="center", zorder=11)


def _draw_footer(fig: Any, text: str) -> None:
    fig.text(0.032, 0.018, _ellipsize(text, 158), color=MUTED, fontsize=7.6, va="center")
    fig.text(0.968, 0.018, "DesktopLUT Calibrator (DLC)", color=MUTED, fontsize=7.6,
             ha="right", va="center")


def _draw_card(
    fig: Any,
    x: float,
    y: float,
    w: float,
    h: float,
    label: str,
    value: str,
    sub: str,
    *,
    status: str = "",
    accent: str = ACCENT,
) -> None:
    from matplotlib.patches import FancyBboxPatch

    box = FancyBboxPatch(
        (x, y), w, h,
        boxstyle="round,pad=0.002,rounding_size=0.012",
        facecolor=CARD_BG, edgecolor=CARD_EDGE, linewidth=1.0,
        transform=fig.transFigure, zorder=2,
    )
    fig.patches.append(box)
    bar = FancyBboxPatch(
        (x, y + 0.012), 0.0055, h - 0.024,
        boxstyle="round,pad=0,rounding_size=0.003",
        facecolor=accent, edgecolor="none",
        transform=fig.transFigure, zorder=3,
    )
    fig.patches.append(bar)

    max_lbl = 27 if status else 36
    fig.text(x + 0.014, y + h - 0.019, _ellipsize(label.upper(), max_lbl),
             color=MUTED, fontsize=7.4, fontweight="bold", va="top", zorder=4)

    if status:
        is_ok = status == "PASS"
        pill_col = GREEN_BG if is_ok else AMBER_BG
        txt_col = GREEN if is_ok else AMBER
        pill = FancyBboxPatch(
            (x + w - 0.048, y + h - 0.035), 0.040, 0.022,
            boxstyle="round,pad=0.001,rounding_size=0.006",
            facecolor=pill_col, edgecolor="none",
            transform=fig.transFigure, zorder=4,
        )
        fig.patches.append(pill)
        fig.text(x + w - 0.028, y + h - 0.024, status, color=txt_col, fontsize=6.6,
                 fontweight="bold", ha="center", va="center", zorder=5)

    val_fs = 15.8 if len(value) <= 20 else (13.8 if len(value) <= 25 else 12.2)
    fig.text(x + 0.014, y + h * 0.49, _ellipsize(value, 30), color=INK,
             fontsize=val_fs, fontweight="bold", va="center", zorder=4)
    fig.text(x + 0.014, y + 0.015, _ellipsize(sub, 58), color=MUTED,
             fontsize=7.3, va="bottom", zorder=4)


_BAR_LABEL_BBOX = {"boxstyle": "round,pad=0.10", "facecolor": CARD_BG, "edgecolor": "none", "alpha": 0.90}


def _style_ax(ax: Any, title: str, subtitle: str = "", *, title_pad: float = 16, sub_y: float = 1.022) -> None:
    ax.spines["top"].set_visible(False)
    ax.spines["right"].set_visible(False)
    ax.grid(True, linestyle="-", alpha=0.65, zorder=0)
    ax.set_axisbelow(True)
    ax.set_title(title, loc="left", fontsize=10.3, fontweight="bold",
                 pad=title_pad if subtitle else 8, color=INK)
    if subtitle:
        ax.text(0.0, sub_y, _ellipsize(subtitle, 96), transform=ax.transAxes,
                fontsize=7.4, color=MUTED, va="bottom")


def _apply_dynamic_nit_log_x(ax: Any, ys: Sequence[float], peak: float | None, *, floor_lo: float = 0.08) -> None:
    from matplotlib.ticker import FixedLocator, FuncFormatter

    valid = [y for y in ys if y is not None and y > 0]
    min_y = min(valid) if valid else floor_lo
    max_y = max(valid) if valid else (peak or 100.0)
    if peak and peak > max_y:
        max_y = peak
    lo = max(0.02, min(floor_lo, min_y * 0.82))
    hi = max(lo * 10.0, max_y * 1.32)

    ax.set_xscale("log")
    ax.set_xlim(lo, hi)
    ticks = _choose_log_ticks(lo, hi, max_ticks=8)
    ax.xaxis.set_major_locator(FixedLocator(ticks))
    ax.xaxis.set_major_formatter(FuncFormatter(_nit_tick_fmt))
    ax.xaxis.set_minor_formatter(FuncFormatter(lambda _v, _p: ""))


def _apply_dynamic_nit_log_y(ax: Any, ys: Sequence[float], peak: float | None, *, floor_lo: float = 0.06) -> None:
    from matplotlib.ticker import FixedLocator, FuncFormatter

    valid = [y for y in ys if y is not None and y > 0]
    min_y = min(valid) if valid else floor_lo
    max_y = max(valid) if valid else (peak or 100.0)
    if peak and peak > max_y:
        max_y = peak
    lo = max(0.01, min(floor_lo, min_y * 0.75))
    hi = max(lo * 10.0, max_y * 1.45)

    ax.set_yscale("log")
    ax.set_ylim(lo, hi)
    ticks = _choose_log_ticks(lo, hi, max_ticks=6)
    ax.yaxis.set_major_locator(FixedLocator(ticks))
    ax.yaxis.set_major_formatter(FuncFormatter(_nit_tick_fmt))
    ax.yaxis.set_minor_formatter(FuncFormatter(lambda _v, _p: ""))


def _status_for(val: float | None, limit: float | None, check_override: bool | None = None) -> str:
    if check_override is not None:
        return "PASS" if check_override else "OVER"
    if val is None or limit is None:
        return ""
    return "PASS" if val <= limit else "OVER"


# ---------------------------------------------------------------------------
# Page renderers
# ---------------------------------------------------------------------------

def _render_page_1(fig: Any, m: dict[str, Any], header_title: str, footer_txt: str) -> None:
    from matplotlib.patches import FancyBboxPatch

    is_hdr = m["is_hdr"]
    metric = m["metric"]
    sc = m["scored"]
    qt = m["quality_targets"]
    checks = m["gate_checks"]

    sub_parts = [f"Target: {m['target_label']}", f"Date: {m['date']}", m["meter_label"]]
    if m["condition_label"]:
        sub_parts.append(m["condition_label"])
    _draw_header(fig, header_title, " | ".join(sub_parts), m["gate_badge"], m["gate_passed"], "Page 1 / 3")

    cw, ch_h = 0.302, 0.120
    xs = [0.032, 0.349, 0.666]
    ys = [0.755, 0.620]

    # Card 1: In-Gamut Accuracy
    c1_status = _status_for(sc["core_avg"], qt["avg_de2000"], checks.get("core_avg"))
    if sc.get("in_gamut_n") and sc["in_gamut_n"] > sc["core_n"] and sc.get("in_gamut_avg") is not None:
        c1_sub = (
            f"Core {sc['core_n']} colors (≤ {qt['avg_de2000']:.1f}) · "
            f"all {sc['in_gamut_n']} in-gamut {_fmt_de(sc['in_gamut_avg'], is_hdr)}"
        )
    else:
        c1_sub = f"Mean over {sc['core_n']} displayable colors (limit ≤ {qt['avg_de2000']:.1f})"
    _draw_card(
        fig, xs[0], ys[0], cw, ch_h,
        "In-Gamut Accuracy" if m["clamped_count"] > 0 else "Color Accuracy",
        f"{_fmt_de(sc['core_avg'], is_hdr)} {metric}" if sc["core_avg"] is not None else "—",
        c1_sub,
        status=c1_status, accent=ACCENT,
    )

    # Card 2: 95th Percentile / Worst
    p95_ok = (
        (checks["core_p95"] and checks.get("core_max", True))
        if "core_p95" in checks else
        (
            sc["core_p95"] is not None and sc["core_p95"] <= qt["p95_de2000"]
            and (sc["core_max"] is None or sc["core_max"] <= qt["max_de2000"])
        )
    )
    _draw_card(
        fig, xs[1], ys[0], cw, ch_h,
        "95th %ile / Worst Color",
        f"{_fmt_de(sc['core_p95'], is_hdr)} / {_fmt_de(sc['core_max'], is_hdr)}",
        f"95% ≤ {_fmt_de(sc['core_p95'], is_hdr)} (limits ≤ {qt['p95_de2000']:.1f} / {qt['max_de2000']:.1f})",
        status="PASS" if p95_ok else ("OVER" if sc["core_p95"] is not None else ""),
        accent=ACCENT,
    )

    # Card 3: Unseen Test Colors (Held-Out) or Content-Weighted Mean fallback
    if m["held_out_available"]:
        ho = m["held_out"]
        ho_main = ho.get("held_out") or {}
        ho_avg = _num(ho_main.get("avg"))
        ho_n = int(_num(ho_main.get("n")) or 0)
        coinc_avg = _num((ho.get("coincident") or {}).get("avg"))
        draws = ho.get("fresh_draws") if isinstance(ho.get("fresh_draws"), dict) else {}
        if (_num(draws.get("n")) or 0) > 0 and _num(draws.get("avg")) is not None:
            ho_sub = f"{ho_n} off-grid colors · {int(draws['n'])} random draws {_fmt_de(float(draws['avg']), is_hdr)}"
        elif coinc_avg is not None:
            ho_sub = f"{ho_n} unseen colors vs {_fmt_de(coinc_avg, is_hdr)} on training set"
        else:
            ho_sub = f"{ho_n} colors >4 codes away from training reads"
        ho_status = _status_for(ho_avg, qt["avg_de2000"], checks.get("held_out_avg"))
        _draw_card(
            fig, xs[2], ys[0], cw, ch_h,
            "Unseen Colors (Held-Out)",
            f"{_fmt_de(ho_avg, is_hdr)} {metric}",
            ho_sub,
            status=ho_status, accent=TEAL,
        )
    else:
        # Fallback when held-out analysis is not present (e.g. verify-only / MHC-only)
        bands = m["bands"]
        w_sum = sum(b["share_pct"] for b in bands)
        cw_mean = (
            sum(b["avg"] * b["share_pct"] for b in bands) / w_sum
            if w_sum > 0 else sc["core_avg"]
        )
        _draw_card(
            fig, xs[2], ys[0], cw, ch_h,
            "Content-Weighted Error",
            f"{_fmt_de(cw_mean, is_hdr)} {metric}" if cw_mean is not None else f"{sc['n_signals']} colors",
            f"Weighted by film brightness share ({sc['n_reads']} total reads)",
            status=_status_for(cw_mean, qt["avg_de2000"]) if cw_mean is not None else "",
            accent=TEAL,
        )

    # Card 4: Grayscale Ramp
    gs_val = sc["grayscale"] if sc["grayscale"] is not None else sc["tube_avg"]
    gs_status = _status_for(
        sc["tube_avg"] if sc["tube_avg"] is not None else gs_val,
        qt["avg_de2000"],
        checks.get("tube_avg"),
    )
    if sc["tube_avg"] is not None:
        gs_sub = f"Near-neutral colors {_fmt_de(sc['tube_avg'], is_hdr)} · {m['transfer_short']} ramp"
    else:
        gs_sub = f"{len(m['grayscale'])} neutral steps · {m['transfer_short']} ramp"
    _draw_card(
        fig, xs[0], ys[1], cw, ch_h,
        "Grayscale & Near-Neutral",
        f"{_fmt_de(gs_val, is_hdr)} {metric}" if gs_val is not None else "—",
        gs_sub,
        status=gs_status, accent=GREEN,
    )

    # Card 5: White Point & Peak
    w_status = _status_for(sc["white"], qt["white_de2000"], checks.get("white"))
    cal_pk = m["calibrated_peak"]
    nat_pk = m["native_peak"]
    if is_hdr and cal_pk and nat_pk and abs(nat_pk - cal_pk) >= 5.0:
        w_sub = f"{m['white_label']} · {_fmt_nits(cal_pk)} nit peak ({_fmt_nits(nat_pk)} native)"
    elif cal_pk:
        w_sub = f"{m['white_label']} white · {_fmt_nits(cal_pk)} nits achieved"
    else:
        w_sub = f"{m['white_label']} target white"
    _draw_card(
        fig, xs[1], ys[1], cw, ch_h,
        "White Point & Luminance",
        f"{_fmt_de(sc['white'], is_hdr)} {metric}" if sc["white"] is not None else "—",
        w_sub,
        status=w_status, accent=GREEN,
    )

    # Card 6: Native Gamut Coverage
    gm = m["gamut"]
    if gm.get("present"):
        c709 = gm.get("cov_709_uv")
        cp3 = gm.get("cov_p3_uv")
        c2020 = gm.get("cov_2020_uv")
        xy_cov = gm.get("xy_cov") or {}
        if is_hdr or gm.get("target_cs") in ("Rec.2020", "Display P3"):
            cov_val = f"{cp3:.1f}% P3 · {c2020:.1f}% 2020" if (cp3 is not None and c2020 is not None) else "Measured"
            cov_sub = f"CIE 1976 u'v' coverage ({c709:.1f}% Rec.709)" if c709 is not None else "CIE 1976 u'v' gamut coverage"
        else:
            cov_val = f"{c709:.1f}% Rec.709" + (f" · {cp3:.0f}% P3" if (cp3 and cp3 >= 85.0) else "") if c709 is not None else "Measured"
            shortfall = xy_cov.get("shortfall") or {}
            if not shortfall:
                cov_sub = "CIE 1976 u'v' area · target primaries fully covered"
            else:
                worst_ch = max(shortfall, key=lambda k: shortfall[k])
                px, py = gm["native"][worst_ch]
                cov_sub = f"CIE 1976 u'v' area · {worst_ch} edge at ({px:.3f}, {py:.3f})"
        _draw_card(fig, xs[2], ys[1], cw, ch_h, "Native Gamut Coverage", cov_val, cov_sub, accent=VIOLET)
    else:
        _draw_card(
            fig, xs[2], ys[1], cw, ch_h,
            "Verification Sample",
            f"{sc['n_signals']} colors ({sc['n_reads']} reads)",
            "Native panel primaries not recorded in this run",
            accent=VIOLET,
        )

    # Chart 1A: Error by Calibration Stage (or Verified Metric Breakdown when no before-stages exist)
    ax1 = fig.add_axes([0.058, 0.214, 0.410, 0.343])
    bs = m["before_scores"]
    stage_entries: list[tuple[str, float, float, float]] = []
    if "raw" in bs:
        stage_entries.append(("Bare Panel\n(Uncalibrated)", bs["raw"]["avg"], bs["raw"]["p95"], bs["raw"]["white"]))
    if "post-mhc" in bs:
        stage_entries.append(("MHC Scanout\n(Matrix + 1D)", bs["post-mhc"]["avg"], bs["post-mhc"]["p95"], bs["post-mhc"]["white"]))
    if sc["core_avg"] is not None:
        final_lbl = "Full Stack\n(MHC + 3D LUT)" if m["deliverables"]["cube_name"] != "None (MHC-only)" else "Calibrated\n(MHC Scanout)"
        stage_entries.append((
            final_lbl,
            float(sc["core_avg"]),
            float(sc["core_p95"] if sc["core_p95"] is not None else sc["core_avg"]),
            float(sc["white"] if sc["white"] is not None else 0.0),
        ))

    if len(stage_entries) >= 2:
        s_labels = [e[0] for e in stage_entries]
        avg_vals = [e[1] for e in stage_entries]
        p95_vals = [e[2] for e in stage_entries]
        wht_real = [e[3] for e in stage_entries]
        # Cap extreme raw outliers (e.g. 10,000-nit PQ request above panel peak) so calibrated bars stay readable
        ref_scale = max(max(avg_vals[-1], p95_vals[-1], qt["p95_de2000"]) * 4.5, 20.0 if not is_hdr else 30.0)
        p95_plot = [min(v, ref_scale) for v in p95_vals]
        wht_plot = [min(v, ref_scale) for v in wht_real]
        avg_plot = [min(v, ref_scale) for v in avg_vals]
        capped_notes: list[str] = []
        for idx_s, (_, ra, rp, rw) in enumerate(stage_entries):
            if rw > ref_scale + 0.5:
                capped_notes.append(f"raw white {rw:.1f}")
            elif rp > ref_scale + 0.5:
                capped_notes.append(f"raw P95 {rp:.1f}")

        x_pos = np.arange(len(s_labels))
        bw = 0.24
        b1 = ax1.bar(x_pos - bw, avg_plot, bw, label="Mean", color=ACCENT, zorder=3)
        b2 = ax1.bar(x_pos, p95_plot, bw, label="95th %ile", color=TEAL, zorder=3)
        b3 = ax1.bar(x_pos + bw, wht_plot, bw, label="White Point", color="#8B5CF6", zorder=3)
        ax1.axhline(qt["avg_de2000"], color=GREEN, linestyle="--", linewidth=1.05, zorder=2,
                    label=f"Mean limit (≤ {qt['avg_de2000']:.1f})")
        ax1.axhline(1.0, color=SLATE, linestyle=":", linewidth=0.9, zorder=2, label="1.0 ≈ just visible")

        ymax = max(max(avg_plot), max(p95_plot), max(wht_plot), qt["avg_de2000"]) * 1.28
        ax1.set_ylim(0, max(ymax, 1.5))
        for bars, reals in ((b1, avg_vals), (b2, p95_vals), (b3, wht_real)):
            for bar, rv in zip(bars, reals, strict=True):
                hb = bar.get_height()
                txt = f"{rv:.1f}" if rv >= 10.0 else f"{rv:.2f}"
                if rv > hb + 0.5:
                    txt += "*"
                ax1.text(bar.get_x() + bar.get_width() / 2, hb + ymax * 0.018, txt,
                         ha="center", va="bottom", fontsize=7.3, fontweight="bold", color=INK,
                         bbox=_BAR_LABEL_BBOX, zorder=5)
        ax1.set_xticks(x_pos)
        ax1.set_xticklabels(s_labels, fontsize=8.0)
        sub1 = (
            f"*Bar capped at {ref_scale:.0f} ({', '.join(capped_notes)} above panel ceiling)"
            if capped_notes else
            "Error reduction across each stage of the calibration pipeline"
        )
        _style_ax(ax1, "Stage Progression (Before → After)", sub1)
        ax1.legend(loc="upper right", fontsize=7.0, frameon=True, facecolor=CARD_BG, edgecolor=CARD_EDGE)
    else:
        # Verify-only / single-stage summary bars
        items = [
            ("In-Gamut\nMean", sc["core_avg"], qt["avg_de2000"], ACCENT),
            ("Grayscale\nMean", sc["grayscale"] if sc["grayscale"] is not None else sc["tube_avg"], qt["avg_de2000"], GREEN),
            ("White\nPoint", sc["white"], qt["white_de2000"], "#8B5CF6"),
            ("In-Gamut\n95th %ile", sc["core_p95"], qt["p95_de2000"], TEAL),
            ("In-Gamut\nWorst", sc["core_max"], qt["max_de2000"], SLATE),
        ]
        items = [(lbl, float(v), lim, col) for lbl, v, lim, col in items if v is not None]
        x_pos = np.arange(len(items))
        vals = [it[1] for it in items]
        lims = [it[2] for it in items]
        bars = ax1.bar(x_pos, vals, 0.46, color=[it[3] for it in items], zorder=3)
        ax1.scatter(x_pos, lims, marker="_", s=260, color=AMBER, linewidths=2.0, zorder=4, label="Gate limit")
        ax1.axhline(1.0, color=SLATE, linestyle=":", linewidth=0.9, zorder=2, label="1.0 ≈ just visible")
        ymax = max(max(vals, default=1.0), max(lims, default=1.5)) * 1.26
        ax1.set_ylim(0, max(ymax, 1.5))
        for bar, v in zip(bars, vals, strict=True):
            ax1.text(bar.get_x() + bar.get_width() / 2, bar.get_height() + ymax * 0.02,
                     f"{v:.2f}", ha="center", va="bottom", fontsize=7.6, fontweight="bold", color=INK,
                     bbox=_BAR_LABEL_BBOX, zorder=5)
        ax1.set_xticks(x_pos)
        ax1.set_xticklabels([it[0] for it in items], fontsize=7.8)
        _style_ax(ax1, "Verified Accuracy vs Target Limits", "No pre-calibration baseline recorded in this run")
        ax1.legend(loc="upper left", fontsize=7.2, frameon=True, facecolor=CARD_BG, edgecolor=CARD_EDGE)
    ax1.set_ylabel(f"Color Error ({metric})", fontsize=8.3, fontweight="bold")

    # Chart 1B: Error by Luminance Band
    ax2 = fig.add_axes([0.548, 0.214, 0.420, 0.343])
    bands = m["bands"]
    if bands:
        b_labels = [f"{b['label']}\n{b['share_pct']}% film (n={b['n']})" for b in bands]
        b_avgs = [b["avg"] for b in bands]
        b_p95s = [b["p95"] for b in bands]
        xb = np.arange(len(bands))
        bw2 = 0.33
        r1 = ax2.bar(xb - bw2 / 2, b_avgs, bw2, label="Band Mean", color=ACCENT, zorder=3)
        r2 = ax2.bar(xb + bw2 / 2, b_p95s, bw2, label="Band 95th %ile", color="#93C5FD",
                     edgecolor=ACCENT, linewidth=0.7, zorder=3)
        ax2.axhline(qt["avg_de2000"], color=GREEN, linestyle="--", linewidth=1.05, zorder=2,
                    label=f"Mean limit (≤ {qt['avg_de2000']:.1f})")
        ax2.axhline(qt["p95_de2000"], color=AMBER, linestyle=":", linewidth=1.05, zorder=2,
                    label=f"95th %ile limit (≤ {qt['p95_de2000']:.1f})")
        ax2.axhline(1.0, color=SLATE, linestyle=":", linewidth=0.85, zorder=2)

        ymax2 = max(max(b_p95s), qt["p95_de2000"]) * 1.28
        ax2.set_ylim(0, max(ymax2, 1.5))
        for bars_grp in (r1, r2):
            for bar in bars_grp:
                hv = bar.get_height()
                ax2.text(bar.get_x() + bar.get_width() / 2, hv + ymax2 * 0.018,
                         f"{hv:.1f}" if hv >= 10.0 else f"{hv:.2f}",
                         ha="center", va="bottom", fontsize=7.4, fontweight="bold", color=INK,
                         bbox=_BAR_LABEL_BBOX, zorder=5)
        ax2.set_xticks(xb)
        ax2.set_xticklabels(b_labels, fontsize=7.2)
        if m["clamped_count"] > 0 and bands[0].get("in_gamut_only"):
            sub2 = (
                f"In-gamut colors (% = film share) · "
                f"{m['clamped_count']} gamut-edge colors scored apart ({m['clamped_avg']:.2f} mean)"
            )
        else:
            sub2 = "Bands show where live-action film pixels sit (% share) vs error in each zone"
        _style_ax(ax2, "Error by Brightness Level", sub2)
        ax2.legend(loc="upper right", ncol=2, fontsize=6.9, frameon=True, facecolor=CARD_BG, edgecolor=CARD_EDGE)
    else:
        ax2.text(0.5, 0.5, "Per-band luminance breakdown unavailable", transform=ax2.transAxes,
                 ha="center", va="center", fontsize=9.0, color=MUTED)
        _style_ax(ax2, "Error by Brightness Level", "")
    ax2.set_ylabel(f"Color Error ({metric})", fontsize=8.3, fontweight="bold")

    # Bottom provenance strip
    prov_box = FancyBboxPatch(
        (0.032, 0.048), 0.936, 0.096,
        boxstyle="round,pad=0.002,rounding_size=0.010",
        facecolor=CARD_BG, edgecolor=CARD_EDGE, linewidth=1.0,
        transform=fig.transFigure, zorder=2,
    )
    fig.patches.append(prov_box)
    fig.text(0.046, 0.129, "INSTALLED DELIVERABLES & PANEL STATE", color=MUTED,
             fontsize=7.4, fontweight="bold", va="top", zorder=3)
    dlv = m["deliverables"]
    line1 = f"MHC Profile: {_ellipsize(dlv['mhc_profile'], 54)}     ·     3D LUT: {_ellipsize(dlv['cube_name'], 58)}"
    fig.text(0.046, 0.103, line1, color=INK, fontsize=8.2, fontweight="bold", va="top", zorder=3)

    if gm.get("present"):
        nat = gm["native"]
        prim_str = (
            f"Native Primaries: R ({nat['R'][0]:.4f}, {nat['R'][1]:.4f})  "
            f"G ({nat['G'][0]:.4f}, {nat['G'][1]:.4f})  "
            f"B ({nat['B'][0]:.4f}, {nat['B'][1]:.4f})"
        )
        line2 = f"{prim_str}     ·     Viewing Layers: {dlv['layers_label']}"
    else:
        line2 = f"Target White: {m['white_label']}     ·     Viewing Layers: {dlv['layers_label']}"
    fig.text(0.046, 0.075, _ellipsize(line2, 132), color=SUB_INK, fontsize=7.8, va="top", zorder=3)

    _draw_footer(fig, footer_txt)


def _render_page_2(fig: Any, m: dict[str, Any], header_title: str, footer_txt: str) -> None:
    is_hdr = m["is_hdr"]
    metric = m["metric"]
    peak = m["calibrated_peak"]
    g_ver = [p for p in m["grayscale"] if (_num(p.get("Y")) or 0.0) >= 0.05]
    raw_tone = [p for p in m["raw_tone"] if (_num(p.get("Y")) or 0.0) >= 0.05]
    ver_tone = [p for p in m["ver_tone"] if (_num(p.get("Y")) or 0.0) >= 0.05]

    gs_ok = _status_for(
        m["scored"]["tube_avg"] if m["scored"]["tube_avg"] is not None else m["scored"]["grayscale"],
        m["quality_targets"]["avg_de2000"],
        m["gate_checks"].get("tube_avg"),
    ) != "OVER"
    _draw_header(
        fig, header_title,
        "Grayscale Luminance Tracking, Tone Curve, Per-Channel RGB Balance & Correlated Color Temperature",
        "GRAYSCALE PASS" if gs_ok else "GRAYSCALE REVIEW", gs_ok, "Page 2 / 3",
    )

    # Top-Left: Luminance Tracking (% Off Target)
    ax1 = fig.add_axes([0.062, 0.525, 0.415, 0.315])
    all_tone_y = [float(p["Y"]) for p in ver_tone] + [float(p["Y"]) for p in g_ver]
    cal_pts = [(float(p["Y"]), float(p["dY"])) for p in ver_tone if float(p["Y"]) >= 0.08 and _num(p.get("dY")) is not None]
    max_cal_dy = max((abs(dy) for _, dy in cal_pts), default=4.0)
    ylim_dy = max(10.0, min(25.0, math.ceil((max_cal_dy + 2.0) / 2.0) * 2.0))

    if raw_tone:
        # Exclude above-peak PQ clipping from the raw tone overlay so in-range tracking is clear
        rt_in = [p for p in raw_tone if not (peak and _num(p.get("tY")) and float(p["tY"]) > peak * 1.03)]
        if rt_in:
            rx = [float(p["Y"]) for p in rt_in]
            ry = [max(-ylim_dy * 1.15, min(ylim_dy * 1.15, float(p["dY"]))) for p in rt_in]
            ax1.plot(rx, ry, linestyle="--", color=SLATE, linewidth=1.25,
                     label="Bare panel", zorder=2)

    gv_jnd = [p for p in g_ver if _num(p.get("jnd")) is not None and float(p["Y"]) >= 0.06]
    if gv_jnd:
        jx = [float(p["Y"]) for p in gv_jnd]
        jy = [min(ylim_dy * 0.95, float(p["jnd"])) for p in gv_jnd]
        ax1.fill_between(jx, [-v for v in jy], jy, color="#CBD5E1", alpha=0.42,
                         label="±1 JND visibility band", zorder=1)

    if cal_pts:
        ax1.plot([x for x, _ in cal_pts], [y for _, y in cal_pts],
                 "-o", color=ACCENT, linewidth=1.75, markersize=4.2, label="Calibrated", zorder=4)
        med_abs_dy = float(np.median([abs(y) for _, y in cal_pts]))
        max_abs_dy = float(np.max([abs(y) for _, y in cal_pts]))
        sub_t = f"0% = exact {m['transfer_short']} target · median |ΔY| {med_abs_dy:.2f}%, max {max_abs_dy:.2f}%"
    else:
        ax1.text(0.5, 0.5, "Grayscale luminance deltas unavailable", transform=ax1.transAxes,
                 ha="center", va="center", fontsize=8.8, color=MUTED)
        sub_t = f"0% = exact {m['transfer_short']} luminance target"

    ax1.axhline(0, color="#475569", linewidth=0.9, zorder=2)
    _apply_dynamic_nit_log_x(ax1, all_tone_y, peak, floor_lo=0.08)
    ax1.set_ylim(-ylim_dy, ylim_dy)
    ax1.set_xlabel("Luminance (nits)", fontsize=8.2)
    ax1.set_ylabel("Luminance Error (%)", fontsize=8.2, fontweight="bold")
    _style_ax(ax1, "Luminance Tracking (% Off Target)", sub_t)
    if cal_pts or raw_tone:
        ax1.legend(loc="lower right", fontsize=7.2, frameon=True, facecolor=CARD_BG, edgecolor=CARD_EDGE)

    # Top-Right: EOTF / Gamma Curve (Target vs Measured)
    ax2 = fig.add_axes([0.555, 0.525, 0.415, 0.315])
    e_pts = sorted(
        [
            p for p in g_ver
            if _num(p.get("signal")) is not None and (_num(p.get("tY")) or 0.0) > 0.04 and float(p["Y"]) > 0.04
            and not (is_hdr and peak and float(p["tY"]) > peak * 1.05)
        ],
        key=lambda p: float(p["signal"]),
    )
    if e_pts:
        esig = [float(p["signal"]) * 100.0 for p in e_pts]
        etY = [float(p["tY"]) for p in e_pts]
        emY = [float(p["Y"]) for p in e_pts]
        tgt_curve_lbl = (
            f"Target ({m['transfer_short']})" if is_hdr else
            f"Target ({m['transfer_short']}" + (f" @ {_fmt_nits(peak)} nits)" if peak else ")")
        )
        ax2.plot(esig, etY, "--", color="#475569", linewidth=1.6, label=tgt_curve_lbl, zorder=2)
        ax2.plot(esig, emY, "o-", color=ACCENT, linewidth=1.55, markersize=4.0, label="Measured", zorder=3)
        max_sig = max(esig)
        ax2.set_xlim(0, min(103.0, max(max_sig * 1.05, 100.0 if not is_hdr else max_sig + 4.0)))
        _apply_dynamic_nit_log_y(ax2, etY + emY, peak, floor_lo=0.06)
        if is_hdr and peak:
            ax2.axhline(peak, color=TEAL, linestyle=":", linewidth=1.1,
                        label=f"Calibrated ceiling ({_fmt_nits(peak)} nits)")
        ax2.legend(loc="lower right", fontsize=7.3, frameon=True, facecolor=CARD_BG, edgecolor=CARD_EDGE)
    else:
        ax2.text(0.5, 0.5, "Tone-curve points unavailable", transform=ax2.transAxes,
                 ha="center", va="center", fontsize=8.8, color=MUTED)
    ax2.set_xlabel("Input Signal (%)", fontsize=8.2)
    ax2.set_ylabel("Luminance (nits)", fontsize=8.2, fontweight="bold")
    _style_ax(ax2, "Luminance Response (Target vs Measured)",
              "Overlap between measured points and dashed reference shows tone-curve fidelity")

    # Bottom-Left: Grayscale RGB Balance
    ax3 = fig.add_axes([0.062, 0.105, 0.415, 0.315])
    rgb_pts = [
        p for p in g_ver
        if _num(p.get("r")) is not None and _num(p.get("g")) is not None and _num(p.get("b")) is not None
        and float(p["Y"]) >= 0.2
    ]
    if rgb_pts:
        xs_rgb = [float(p["Y"]) for p in rgb_pts]
        r_lv = [100.0 + float(p["r"]) for p in rgb_pts]
        g_lv = [100.0 + float(p["g"]) for p in rgb_pts]
        b_lv = [100.0 + float(p["b"]) for p in rgb_pts]
        max_dev = max(abs(v - 100.0) for v in (r_lv + g_lv + b_lv))
        half_span = max(5.0, min(15.0, math.ceil(max_dev + 1.5)))
        ax3.axhspan(98, 102, color=GREEN_BG, alpha=0.55, label="±2% neutral band", zorder=1)
        ax3.axhline(100, color="#475569", linewidth=0.9, zorder=2)
        ax3.plot(xs_rgb, r_lv, "-o", color="#EF4444", lw=1.55, ms=3.6, label="Red", zorder=4)
        ax3.plot(xs_rgb, g_lv, "-s", color="#22C55E", lw=1.55, ms=3.4, label="Green", zorder=4)
        ax3.plot(xs_rgb, b_lv, "-^", color="#3B82F6", lw=1.55, ms=3.6, label="Blue", zorder=4)
        _apply_dynamic_nit_log_x(ax3, xs_rgb, peak, floor_lo=0.2)
        ax3.set_ylim(100.0 - half_span, 100.0 + half_span)
        ax3.legend(loc="lower right", ncol=2, fontsize=7.1, frameon=True, facecolor=CARD_BG, edgecolor=CARD_EDGE)
    else:
        ax3.text(0.5, 0.5, "Per-channel RGB balance unavailable", transform=ax3.transAxes,
                 ha="center", va="center", fontsize=8.8, color=MUTED)
    ax3.set_xlabel("Luminance (nits)", fontsize=8.2)
    ax3.set_ylabel("Relative Channel Level (%)", fontsize=8.2, fontweight="bold")
    _style_ax(ax3, "Grayscale RGB Balance",
              f"100% = target {m['white_label']} ratio · channels within ±2% avoid visible grey tint")

    # Bottom-Right: CCT & Neutral Error
    ax4 = fig.add_axes([0.555, 0.105, 0.372, 0.315])
    cct_pts = [p for p in g_ver if _num(p.get("cct")) is not None and float(p["Y"]) >= 0.2]
    tgt_cct = m["target_cct"]
    if cct_pts:
        xs_c = [float(p["Y"]) for p in cct_pts]
        ys_c = [float(p["cct"]) for p in cct_pts]
        ax4.axhspan(tgt_cct - 100.0, tgt_cct + 100.0, color=GREEN_BG, alpha=0.55,
                    label=f"{int(round(tgt_cct))} ± 100 K", zorder=1)
        ax4.axhline(tgt_cct, color="#475569", linestyle="--", linewidth=1.0,
                    label=f"Target ({int(round(tgt_cct))} K)", zorder=2)
        ax4.plot(xs_c, ys_c, "-o", color=ACCENT, lw=1.75, ms=4.0, label="Measured CCT", zorder=4)
        _apply_dynamic_nit_log_x(ax4, xs_c, peak, floor_lo=0.2)
        lo_c = min(tgt_cct - 260.0, min(ys_c) - 120.0)
        hi_c = max(tgt_cct + 320.0, max(ys_c) + 180.0)
        ax4.set_ylim(lo_c, hi_c)

        de_pts = [(float(p["Y"]), float(p["de"])) for p in cct_pts if _num(p.get("de")) is not None]
        if de_pts:
            ax4b = ax4.twinx()
            ax4b.spines["top"].set_visible(False)
            ax4b.spines["right"].set_color("#CBD5E1")
            ax4b.plot([x for x, _ in de_pts], [d for _, d in de_pts],
                      ":d", color=AMBER, lw=1.3, ms=3.6, label=f"Neutral {metric}", zorder=3)
            ax4b.set_ylabel(f"Neutral Error ({metric})", fontsize=8.0, color=AMBER, fontweight="bold", labelpad=6)
            ax4b.tick_params(axis="y", colors=AMBER, labelsize=7.8)
            max_de_c = max(d for _, d in de_pts)
            ax4b.set_ylim(0, max(3.2 if is_hdr else 1.6, max_de_c * 1.55))
            h1, l1 = ax4.get_legend_handles_labels()
            h2, l2 = ax4b.get_legend_handles_labels()
            ax4.legend(h1 + h2, l1 + l2, loc="upper right", ncol=2, fontsize=6.6,
                       frameon=True, facecolor=CARD_BG, edgecolor=CARD_EDGE)
        else:
            ax4.legend(loc="upper right", fontsize=7.0, frameon=True, facecolor=CARD_BG, edgecolor=CARD_EDGE)
    else:
        ax4.text(0.5, 0.5, "Correlated color temperature unavailable (≥ 0.2 nit)", transform=ax4.transAxes,
                 ha="center", va="center", fontsize=8.8, color=MUTED)

    ax4.set_xlabel("Luminance (nits)", fontsize=8.2)
    ax4.set_ylabel("Correlated Color Temp (K)", fontsize=8.2, fontweight="bold")
    _style_ax(ax4, "Correlated Color Temperature & Neutral Error",
              f"CCT stability around {int(round(tgt_cct))} K and per-step neutral error above 0.2 nits")

    _draw_footer(fig, footer_txt)


def _render_page_3(fig: Any, m: dict[str, Any], header_title: str, footer_txt: str) -> None:
    from matplotlib.patches import Polygon

    is_hdr = m["is_hdr"]
    metric = m["metric"]
    qt = m["quality_targets"]

    if m["held_out_available"]:
        ho_ok = _status_for(
            _num((m["held_out"].get("held_out") or {}).get("avg")),
            qt["avg_de2000"],
            m["gate_checks"].get("held_out_avg"),
        ) != "OVER"
        p3_badge = "HELD-OUT PASS" if ho_ok else "HELD-OUT REVIEW"
        p3_ok = ho_ok
    else:
        p3_badge = "GAMUT & HUES"
        p3_ok = m["gate_passed"]

    _draw_header(
        fig, header_title,
        "CIE 1931 Chromaticity Tracking, Accuracy by Hue Family & LUT Interpolation Validation",
        p3_badge, p3_ok, "Page 3 / 3",
    )

    # Left: CIE 1931 xy Chromaticity
    ax1 = fig.add_axes([0.052, 0.115, 0.405, 0.715])
    poly = Polygon(CIE_LOCUS, closed=True, facecolor="#F1F5F9", edgecolor="#94A3B8", linewidth=1.1, zorder=1)
    ax1.add_patch(poly)

    def _draw_tri(prims: dict[str, Sequence[float]], **kw: Any) -> None:
        pts_t = np.array([prims["R"], prims["G"], prims["B"], prims["R"]], dtype=float)
        ax1.plot(pts_t[:, 0], pts_t[:, 1], **kw)

    tgt_cs = m["target_cs_key"]
    if tgt_cs == "Rec.2020":
        _draw_tri(STANDARD_PRIMARIES["Rec.2020"], color=INK, linewidth=1.6, label="Rec.2020 target", zorder=3)
        _draw_tri(STANDARD_PRIMARIES["Display P3"], color=TEAL, linewidth=1.1, linestyle=":", label="DCI-P3 ref", zorder=3)
    elif tgt_cs == "Display P3":
        _draw_tri(STANDARD_PRIMARIES["Display P3"], color=INK, linewidth=1.6, label="DCI-P3 target", zorder=3)
        _draw_tri(STANDARD_PRIMARIES["Rec.709"], color=TEAL, linewidth=1.0, linestyle=":", label="Rec.709 ref", zorder=3)
    else:
        _draw_tri(STANDARD_PRIMARIES["Rec.709"], color=INK, linewidth=1.6, label="Rec.709 / sRGB target", zorder=3)

    if m["gamut"].get("present"):
        _draw_tri(m["gamut"]["native"], color="#64748B", linewidth=1.3, linestyle="--",
                  label="Native panel gamut", zorder=2)

    cie_v = m["cie_points"]
    vmax = max(qt["p95_de2000"], 6.0 if is_hdr else 2.0)
    if cie_v:
        for p in cie_v:
            ax1.plot([p["tx"], p["x"]], [p["ty"], p["y"]], color="#94A3B8", linewidth=0.55, alpha=0.60, zorder=4)
        ax1.scatter(
            [p["tx"] for p in cie_v], [p["ty"] for p in cie_v],
            facecolors="none", edgecolors="#475569", s=25, linewidths=0.5, alpha=0.55, zorder=4,
        )
        ing_pts = [p for p in cie_v if not p.get("clamped")]
        clm_pts = [p for p in cie_v if p.get("clamped")]
        sc_artist = None
        if ing_pts:
            sc_artist = ax1.scatter(
                [p["x"] for p in ing_pts], [p["y"] for p in ing_pts],
                c=[min(p["de"], vmax) for p in ing_pts],
                cmap="RdYlGn_r", vmin=0.0, vmax=vmax,
                s=22, marker="o", edgecolors="#1E293B", linewidths=0.45, zorder=5,
            )
        if clm_pts:
            sc_clm = ax1.scatter(
                [p["x"] for p in clm_pts], [p["y"] for p in clm_pts],
                c=[min(p["de"], vmax) for p in clm_pts],
                cmap="RdYlGn_r", vmin=0.0, vmax=vmax,
                s=24, marker="D", edgecolors="#1E293B", linewidths=0.45, alpha=0.85,
                label="Gamut-edge clamped", zorder=5,
            )
            if sc_artist is None:
                sc_artist = sc_clm
        if sc_artist is not None:
            cbar = fig.colorbar(sc_artist, ax=ax1, fraction=0.040, pad=0.025, shrink=0.68)
            cbar.set_label(f"Patch Error ({metric})", fontsize=7.6, fontweight="bold")
            cbar.ax.tick_params(labelsize=7.3)

    wx, wy = m["white_xy"]
    ax1.plot(wx, wy, "+", color=INK, markersize=10, markeredgewidth=1.4,
             label=f"{m['white_label']} white", zorder=6)

    ax1.set_xlim(0.0, 0.76)
    ax1.set_ylim(0.0, 0.86)
    ax1.set_aspect("equal", adjustable="box")
    ax1.set_xlabel("CIE x", fontsize=8.4, fontweight="bold")
    ax1.set_ylabel("CIE y", fontsize=8.4, fontweight="bold")
    cie_sub = f"{len(cie_v)} verified signals — open circle = target, filled = measured"
    _style_ax(ax1, "CIE 1931 xy Chromaticity", cie_sub, title_pad=20, sub_y=1.008)
    ax1.legend(loc="upper right", fontsize=7.0, frameon=True, facecolor=CARD_BG, edgecolor=CARD_EDGE)

    # Top-Right: Accuracy by Hue Family
    ax2 = fig.add_axes([0.585, 0.525, 0.385, 0.315])
    hues = m["hue_families"]
    fam_colors = ["#EF4444", "#EAB308", "#22C55E", "#06B6D4", "#3B82F6", "#D946EF"]
    if any(h["n"] > 0 for h in hues):
        f_avgs = [h["avg"] for h in hues]
        f_maxs = [h["max"] for h in hues]
        xf = np.arange(len(hues))
        bars_a = ax2.bar(xf - 0.17, f_avgs, 0.32, color=fam_colors, alpha=0.90,
                         edgecolor="#1E293B", linewidth=0.5, label="Mean", zorder=3)
        bars_m = ax2.bar(xf + 0.17, f_maxs, 0.32, color=fam_colors, alpha=0.33,
                         edgecolor=fam_colors, linewidth=1.0, label="Worst", zorder=3)
        ax2.axhline(qt["avg_de2000"], color=GREEN, linestyle="--", linewidth=1.05, zorder=2,
                    label=f"Mean limit (≤ {qt['avg_de2000']:.1f})")
        ax2.axhline(1.0, color=SLATE, linestyle=":", linewidth=0.85, zorder=2)

        ymax_f = max(max(f_maxs), qt["avg_de2000"]) * 1.44
        ax2.set_ylim(0, max(ymax_f, 1.5))
        for h_info, b in zip(hues, bars_a, strict=True):
            if h_info["n"] == 0:
                continue
            hv = b.get_height()
            ax2.text(b.get_x() + b.get_width() / 2, hv + ymax_f * 0.018, f"{hv:.2f}",
                     ha="center", va="bottom", fontsize=7.2, fontweight="bold", color=INK,
                     bbox=_BAR_LABEL_BBOX, zorder=5)
        for h_info, b in zip(hues, bars_m, strict=True):
            if h_info["n"] == 0:
                continue
            hv = b.get_height()
            ax2.text(b.get_x() + b.get_width() / 2, hv + ymax_f * 0.018, f"{hv:.2f}",
                     ha="center", va="bottom", fontsize=6.8, color=MUTED,
                     bbox=_BAR_LABEL_BBOX, zorder=5)
        ax2.set_xticks(xf)
        ax2.set_xticklabels([f"{h['name']}\n(n={h['n']})" for h in hues], fontsize=7.6)
        worst_h = max([h for h in hues if h["n"] > 0], key=lambda h: h["max"])
        sub_h = f"In-gamut chromatic signals · peak single-color error in {worst_h['name']} ({worst_h['max']:.2f})"
        _style_ax(ax2, "In-Gamut Error by Hue Family", sub_h)
        ax2.legend(loc="upper right", ncol=3, fontsize=6.7, frameon=True, facecolor=CARD_BG, edgecolor=CARD_EDGE)
    else:
        ax2.text(0.5, 0.5, "No chromatic patches in verification set (grayscale-only run)",
                 transform=ax2.transAxes, ha="center", va="center", fontsize=8.6, color=MUTED)
        _style_ax(ax2, "In-Gamut Error by Hue Family", "")
    ax2.set_ylabel(f"Color Error ({metric})", fontsize=8.2, fontweight="bold")

    # Bottom-Right: Held-Out Interpolation Check (or Patch Error Distribution fallback)
    ax3 = fig.add_axes([0.585, 0.105, 0.385, 0.315])
    ho = m["held_out"]
    groups: list[tuple[str, float, float, int, str]] = []
    if m["held_out_available"]:
        bucket_specs = [
            ("coincident", "Trained\n(≤1 code)", SLATE),
            ("near", "Adjacent\n(1–4 codes)", "#60A5FA"),
            ("strict_held_out", "Unseen\n(>4 codes)", TEAL),
            ("fresh_draws", "Random\nDraws", GREEN),
        ]
        for b_key, b_lbl, b_col in bucket_specs:
            blk = ho.get(b_key)
            if isinstance(blk, dict) and (_num(blk.get("n")) or 0) > 0 and _num(blk.get("avg")) is not None:
                groups.append((
                    b_lbl,
                    float(blk["avg"]),
                    float(_num(blk.get("p95")) or float(blk["avg"])),
                    int(blk["n"]),
                    b_col,
                ))
        if not any(g[0].startswith("Unseen") for g in groups):
            ho_m = ho.get("held_out")
            if isinstance(ho_m, dict) and (_num(ho_m.get("n")) or 0) > 0 and _num(ho_m.get("avg")) is not None:
                groups.append((
                    "Unseen\n(>4 codes)",
                    float(ho_m["avg"]),
                    float(_num(ho_m.get("p95")) or float(ho_m["avg"])),
                    int(ho_m["n"]),
                    TEAL,
                ))

    if len(groups) >= 2:
        xg = np.arange(len(groups))
        g_avgs = [g[1] for g in groups]
        g_p95s = [g[2] for g in groups]
        g_cols = [g[4] for g in groups]
        ba = ax3.bar(xg - 0.17, g_avgs, 0.32, color=g_cols, edgecolor="#1E293B",
                     linewidth=0.5, label="Mean", zorder=3)
        bp = ax3.bar(xg + 0.17, g_p95s, 0.32, color=g_cols, alpha=0.33,
                     edgecolor=g_cols, linewidth=1.0, label="95th %ile", zorder=3)
        ax3.axhline(qt["avg_de2000"], color=GREEN, linestyle="--", linewidth=1.05, zorder=2,
                    label=f"Mean limit (≤ {qt['avg_de2000']:.1f})")
        ax3.axhline(1.0, color=SLATE, linestyle=":", linewidth=0.85, zorder=2)

        ymax_g = max(max(g_p95s), qt["avg_de2000"]) * 1.40
        ax3.set_ylim(0, max(ymax_g, 1.5))
        for b in ba:
            hv = b.get_height()
            ax3.text(b.get_x() + b.get_width() / 2, hv + ymax_g * 0.020, f"{hv:.2f}",
                     ha="center", va="bottom", fontsize=7.5, fontweight="bold", color=INK,
                     bbox=_BAR_LABEL_BBOX, zorder=5)
        for b in bp:
            hv = b.get_height()
            ax3.text(b.get_x() + b.get_width() / 2, hv + ymax_g * 0.020, f"{hv:.2f}",
                     ha="center", va="bottom", fontsize=7.0, color=MUTED,
                     bbox=_BAR_LABEL_BBOX, zorder=5)
        ax3.set_xticks(xg)
        ax3.set_xticklabels([f"{g[0]}\n(n={g[3]})" for g in groups], fontsize=7.5)
        ax3.set_ylabel(f"Color Error ({metric})", fontsize=8.2, fontweight="bold")
        _style_ax(ax3, "Interpolation Check: Trained vs Unseen Colors",
                  "Comparable error on off-training colors confirms smooth 3D LUT interpolation")
        ax3.legend(loc="upper right", ncol=3, fontsize=6.7, frameon=True, facecolor=CARD_BG, edgecolor=CARD_EDGE)
    else:
        # Fallback when held-out split is unavailable: perceptual error distribution across verified colors
        ing_des = [p["de"] for p in cie_v if not p.get("clamped")]
        if not ing_des and cie_v:
            ing_des = [p["de"] for p in cie_v]
        if ing_des:
            bins_spec = [
                ("< 1.0\nImperceptible", 0.0, 1.0, GREEN),
                ("1.0–2.0\nSubtle", 1.0, 2.0, TEAL),
                ("2.0–3.0\nWithin Tol.", 2.0, 3.0, "#60A5FA"),
                ("> 3.0\nVisible", 3.0, float("inf"), AMBER),
            ]
            counts = [sum(1 for d in ing_des if lo <= d < hi) for _, lo, hi, _ in bins_spec]
            total_n = max(1, len(ing_des))
            pcts = [100.0 * c / total_n for c in counts]
            xb = np.arange(len(bins_spec))
            bars_d = ax3.bar(xb, pcts, 0.50, color=[b[3] for b in bins_spec],
                             edgecolor="#1E293B", linewidth=0.5, zorder=3)
            ax3.set_ylim(0, max(max(pcts) * 1.25, 25.0))
            for bar, c, pct in zip(bars_d, counts, pcts, strict=True):
                ax3.text(bar.get_x() + bar.get_width() / 2, bar.get_height() + 1.8,
                         f"{pct:.0f}% ({c})", ha="center", va="bottom",
                         fontsize=7.4, fontweight="bold", color=INK)
            ax3.set_xticks(xb)
            ax3.set_xticklabels([b[0] for b in bins_spec], fontsize=7.5)
            ax3.set_ylabel("Share of Verified Colors (%)", fontsize=8.2, fontweight="bold")
            _style_ax(ax3, "Verified Error Distribution (In-Gamut)",
                      f"{total_n} signals · held-out training split not recorded for this run")
        else:
            ax3.text(0.5, 0.5, "Held-out split and per-patch errors unavailable",
                     transform=ax3.transAxes, ha="center", va="center", fontsize=8.6, color=MUTED)
            _style_ax(ax3, "Verification Distribution", "")

    _draw_footer(fig, footer_txt)


# ---------------------------------------------------------------------------
# Public entry points & CLI
# ---------------------------------------------------------------------------

def default_pdf_path(run_dir: Path | str, model: dict[str, Any] | None = None) -> Path:
    root = Path(run_dir)
    if root.is_file():
        root = root.parent
    m = model or extract_report_model(root)
    disp_tok = _sanitize_filename(m["display"])
    date_tok = _sanitize_filename(m["date"]) if m["date"] != "—" else " undated"
    fname = f"{disp_tok}_{m['mode']}_{date_tok.strip()}_Report.pdf"
    if (root / "dlc_state.json").is_file() or (root / "reports").is_dir():
        return root / "reports" / fname
    return root / fname


def generate_pdf_report(
    run_dir: Path | str,
    out_path: Path | str | None = None,
    *,
    report_json: Path | str | None = None,
) -> Path:
    """Render a 3-page visual calibration report PDF from ``run_dir`` and return its path."""
    try:
        import matplotlib
    except ImportError as exc:
        raise RuntimeError("matplotlib is required to generate PDF reports") from exc

    # Select non-interactive backend safely without crashing if pyplot is already loaded
    if matplotlib.get_backend().lower() != "agg" and "matplotlib.pyplot" not in sys.modules:
        matplotlib.use("Agg")
    import matplotlib.pyplot as plt
    from matplotlib.backends.backend_pdf import PdfPages

    model = extract_report_model(run_dir, report_json=report_json)
    pdf_out = Path(out_path) if out_path is not None else default_pdf_path(run_dir, model)
    pdf_out.parent.mkdir(parents=True, exist_ok=True)

    is_hdr = model["is_hdr"]
    scale_hint = (
        f"Scale: ΔE ITP (ITU-R BT.2124) — 1.0 ≈ just visible, ≤ {model['quality_targets']['avg_de2000']:.1f} target mean"
        if is_hdr else
        f"Scale: CIEDE2000 — 1.0 ≈ visibility threshold, ≤ {model['quality_targets']['avg_de2000']:.1f} target mean"
    )
    header_title = f"{model['display']}  ·  {model['mode']} Calibration Report"
    footer_txt = f"{scale_hint}   ·   Run: {model['run_name']}"

    with plt.rc_context(RC_STYLE):
        with PdfPages(pdf_out) as pdf:
            for renderer in (_render_page_1, _render_page_2, _render_page_3):
                fig = plt.figure(figsize=(11.0, 8.5), dpi=150)
                try:
                    renderer(fig, model, header_title, footer_txt)
                    pdf.savefig(fig)
                finally:
                    plt.close(fig)

    return pdf_out


def _build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="python -m dlc.pdf_report",
        description="Generate a 3-page visual PDF calibration report from a DLC run or results directory.",
    )
    parser.add_argument("run_dir", type=Path, help="Path to the DLC run directory (or results folder)")
    parser.add_argument("--out", "-o", type=Path, default=None, help="Output PDF file path")
    parser.add_argument(
        "--report-json",
        type=Path,
        default=None,
        help="Optional explicit report.json path to merge with run artifacts",
    )
    return parser


def main(argv: Sequence[str] | None = None) -> int:
    parser = _build_parser()
    args = parser.parse_args(list(argv) if argv is not None else None)
    try:
        written = generate_pdf_report(args.run_dir, args.out, report_json=args.report_json)
    except (FileNotFoundError, ValueError, RuntimeError) as exc:
        print(f"dlc.pdf_report: error: {exc}", file=sys.stderr)
        return 1
    print(f"Wrote {written} ({written.stat().st_size:,} bytes)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
