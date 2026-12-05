"""Render a self-contained HTML run report — a permanent artifact the Export button writes.

It embeds the run state + chart data and inlines the shared chart renderer (``charts.js``),
so the file opens later with no server and reproduces the dashboard's charts. The summary
numbers are server-rendered as static HTML, so they're legible even with scripting off.
Stdlib-only (html + json), like the rest of the dashboard.
"""

from __future__ import annotations

import html
import json
from pathlib import Path
from typing import Any, Optional


def _num(v: Any, d: int = 2) -> str:
    try:
        return f"{float(v):.{d}f}"
    except (TypeError, ValueError):
        return "—"


def _row(label: str, value: Any) -> str:
    return f"<tr><th>{html.escape(label)}</th><td>{html.escape('' if value is None else str(value))}</td></tr>"


def _de_table(de: dict[str, Any]) -> str:
    if not de:
        return "<p class='muted'>No scored ΔE yet (verify has not run).</p>"
    cells = [("avg", de.get("avg")), ("95th", de.get("p95")), ("99th", de.get("p99")),
             ("max", de.get("max")), ("white", de.get("white")),
             ("grayscale", de.get("grayscale")), ("colour", de.get("colour"))]
    tds = "".join(f"<div class='bn'><b>{_num(v)}</b><label>{html.escape(k)}</label></div>" for k, v in cells)
    src = de.get("phase") or ""
    # The §0 practical split when the scored event carried it: core (Rec.709 ≤ ref-white,
    # reachable) is the practical verdict; "gamut floor" isolates unreachable-target
    # residuals so the headline is never frontier-dominated.
    practical = de.get("practical") or {}
    extra = ""
    # Content-weighted FIRST (owner 2026-10-09: practical numbers lead) — the error content sees +
    # the share of content no patch reaches; evidence, no gate reads it. Zones underneath.
    lead = (practical.get("content_weighted") or {}).get("headline") or {}
    if lead.get("score") is not None:
        gap = lead.get("coverage_gap_pct")
        weak = lead.get("weak_evidence_score_share_pct")
        extra += (f"<p><b>{html.escape(str(lead.get('label') or 'content-weighted'))}: "
                  f"{_num(lead.get('score'))}</b>"
                  + (f" (raw {_num(lead.get('score_raw'))})" if lead.get("black_aware") else "")
                  + (f" · coverage gap {_num(gap, 1)} %" if gap is not None else "")
                  + (f" · {_num(weak, 1)} % of it on weak reads" if weak is not None else "")
                  + (f" · noise bias-corrected variant {_num(lead.get('score_bias_corrected'))}"
                     if lead.get("score_bias_corrected") is not None else "")
                  + "</p>")
    core = practical.get("core") or {}
    clamped = practical.get("clamped") or {}
    if core.get("n"):
        extra += (f"<p class='muted'>practical core (Rec.709 ≤ ref-white): "
                  f"avg {_num(core.get('avg'))} · max {_num(core.get('max'))} "
                  f"over {html.escape(str(core.get('n')))} patches</p>")
    if clamped.get("n"):
        extra += (f"<p class='muted'>at gamut floor (unreachable targets): "
                  f"avg {_num(clamped.get('avg'))} over {html.escape(str(clamped.get('n')))} patches</p>")
    return f"<div class='bignums'>{tds}</div><p class='muted'>source: {html.escape(str(src))}</p>{extra}"


def _safe_json(obj: Any) -> str:
    # Embed in a <script> without letting a literal </script> or HTML comment break out.
    return (json.dumps(obj, separators=(",", ":"))
            .replace("</", "<\\/").replace("<!--", "<\\!--"))


def render_report_html(snap: dict[str, Any], charts: dict[str, Any], exported_at: str,
                       assets_dir: Path) -> str:
    """Build the standalone report HTML for one point-in-time snapshot."""
    h = snap.get("header") or {}
    white = h.get("white") or {}
    counters = snap.get("counters") or {}
    timers = snap.get("timers") or {}
    run_id = h.get("run_id") or snap.get("run_id") or "run"

    summary = "".join([
        _row("run", run_id),
        _row("display", h.get("display")),
        _row("monitor", h.get("monitor")),
        _row("mode", h.get("mode")),
        _row("flow", h.get("flow")),
        _row("bit depth", h.get("bit_depth")),
        _row("target", h.get("target")),
        _row("gamma", h.get("gamma")),
        _row("white", (f"{_num(white.get('cct'),0)} K  ({_num((white.get('xy') or [None,None])[0],4)}, "
                       f"{_num((white.get('xy') or [None,None])[1],4)})" if white else None)),
        _row("ccmx", h.get("ccmx")),
        _row("spd", h.get("spd")),
        _row("status", snap.get("run_status")),
        _row("patches", f"{counters.get('patches_done', 0)} / {counters.get('patches_total', 0)}"),
        _row("reads (ok/fail)", f"{counters.get('reads_ok', 0)} / {counters.get('reads_failed', 0)}"),
        _row("run elapsed", _num(timers.get("run_elapsed_s"), 0) + " s" if timers.get("run_elapsed_s") is not None else None),
        _row("exported", exported_at),
    ])

    try:
        charts_js = (assets_dir / "charts.js").read_text(encoding="utf-8")
    except OSError:
        charts_js = ""

    chart_cards = "".join(
        f'<figure class="chart"><figcaption>{html.escape(title)}</figcaption>'
        f'<div data-chart="{key}"></div></figure>'
        for key, title in (("cie", "Color Accuracy · CIE 1931"), ("eotf", "Tone Response · EOTF"),
                           ("shadow", "Shadow Tracking · log EOTF"),
                           ("graycct", "Grayscale CCT"), ("grayduv", "Grayscale Duv"),
                           ("graybalance", "Grayscale RGB Balance"),
                           ("colorlum", "Color Luminance"), ("dist", "ΔE Distribution"),
                           ("offenders", "Worst Patches"),
                           ("convergence", "Convergence · ΔE over run"),
                           ("drift", "Channel Drift · thermal")))

    payload = _safe_json({"charts": charts, "header": h})

    # ΔE metric label: dE_ITP for HDR, CIEDE2000 for SDR (matches the spine's scorer). Prefer the
    # scored event's own metric name; fall back to the header's HDR flag.
    de = snap.get("de") or {}
    metric_name = de.get("metric")
    if metric_name:
        de_label = "ΔE · ITP" if "itp" in str(metric_name).lower() else "ΔE2000"
    else:
        is_hdr = bool(h.get("is_hdr")) if h.get("is_hdr") is not None else \
            str(h.get("content_mode") or h.get("mode", "")).upper() == "HDR"
        de_label = "ΔE · ITP" if is_hdr else "ΔE2000"

    return f"""<!DOCTYPE html>
<html lang="en"><head><meta charset="utf-8"/>
<title>DLC report · {html.escape(str(run_id))}</title>
<style>{_REPORT_CSS}</style></head>
<body>
<h1>DLC calibration report</h1>
<div class="cols">
  <section class="card"><h2>Summary</h2><table class="kv">{summary}</table></section>
  <section class="card"><h2>{html.escape(de_label)}</h2>{_de_table(de)}</section>
</div>
<section class="card"><h2>Charts</h2><div class="charts" id="charts">{chart_cards}</div></section>
<p class="muted">Generated by the DLC mission-control dashboard — self-contained (no server needed).</p>
<script id="report-data" type="application/json">{payload}</script>
<script>{charts_js}</script>
<script>
(function(){{
  try {{
    var D = JSON.parse(document.getElementById("report-data").textContent);
    if (window.DLCCharts) window.DLCCharts.renderInto(document.getElementById("charts"), D.charts, D.header);
  }} catch (e) {{ console.error("report render failed", e); }}
}})();
</script>
</body></html>"""


_REPORT_CSS = """
:root{--bg:#0a0a0b;--panel:#151517;--edge:#2c2c31;--ink:#e8e8ea;--dim:#9a9aa0;--accent:#c9a227;
--good:#6fae5e;--mono:ui-monospace,Consolas,monospace}
*{box-sizing:border-box}body{background:var(--bg);color:var(--ink);font-family:Segoe UI,system-ui,sans-serif;
margin:0;padding:20px;font-size:13px}h1{font-size:18px;margin:0 0 14px;font-family:var(--mono)}
h2{font-size:12px;text-transform:uppercase;letter-spacing:1px;color:var(--dim);margin:0 0 10px;font-family:var(--mono)}
.cols{display:flex;gap:14px;flex-wrap:wrap;margin-bottom:14px}
.card{background:var(--panel);border:1px solid var(--edge);border-radius:8px;padding:14px;flex:1 1 320px}
table.kv{width:100%;border-collapse:collapse}table.kv th{text-align:left;color:var(--dim);font-weight:400;
padding:2px 8px 2px 0;white-space:nowrap}table.kv td{font-family:var(--mono);padding:2px 0}
.bignums{display:grid;grid-template-columns:repeat(4,1fr);gap:8px}.bn{background:#1c1c20;border-radius:6px;
padding:8px;text-align:center}.bn b{display:block;font-family:var(--mono);font-size:17px;color:var(--good)}
.bn label{color:var(--dim);font-size:10px;text-transform:uppercase}.muted{color:#5c5c62;font-size:11px}
.charts{display:grid;grid-template-columns:repeat(auto-fill,minmax(330px,1fr));gap:14px;align-items:stretch}
.chart{background:#151517;border:1px solid var(--edge);border-radius:8px;padding:8px;margin:0}
.chart figcaption{color:var(--dim);font-size:11px;text-transform:uppercase;letter-spacing:.5px;margin-bottom:6px;font-family:var(--mono)}
.chart-svg{width:100%;height:auto;display:block}
.ch-area{fill:#0d0d0e;stroke:#242428}.ch-grid{stroke:#1c1c20;stroke-width:.5}.ch-tick{fill:#5c5c62;font-size:9px;font-family:var(--mono)}
.ch-locus{stroke:#8a8a90;stroke-width:1;stroke-dasharray:3 2}.ch-gamut{fill:none;stroke:#4a4a50;stroke-width:1}
.ch-gamut-measured{fill:none;stroke:#c9a227;stroke-width:1;stroke-dasharray:2 2;opacity:.85}.ch-note-measured{fill:#c9a227;font-size:10px;font-family:var(--mono)}
.ch-pt{fill:#b0b0b4;opacity:.7;stroke:#6a6a72;stroke-width:.4}.ch-pt-n{fill:#e8e8ea;opacity:.85;stroke:#2a2a2e;stroke-width:.4}.ch-white{fill:#fff;stroke:#000;stroke-width:.5}
.ch-line{stroke:var(--accent);stroke-width:1.5}.ch-line-max{stroke:#9a9aa0;stroke-width:1}.ch-ref{stroke:#8a8a90;stroke-width:1;stroke-dasharray:4 3}
.ch-dot{fill:var(--accent)}.ch-dot-max{fill:#9a9aa0}.ch-dot-dim{fill:#2a2a2e;stroke:#5c5c62;stroke-width:.7;opacity:.8}.ch-carried{opacity:.25}.ch-guide{stroke:var(--accent);stroke-width:.8;stroke-dasharray:5 4;opacity:.7}
.ch-axis0{stroke:#6a6a70;stroke-width:1}.ch-note{fill:#9a9aa0;font-size:10px;font-family:var(--mono)}
.ch-empty{fill:#5c5c62;font-size:12px;font-family:var(--mono)}
.ch-cie-bg{fill:#18181c;stroke:none}.ch-target-cross{stroke:#fff;stroke-width:.8;opacity:.8}
.ch-band-green{fill:rgba(111,174,94,.10)}.ch-band-magenta{fill:rgba(192,111,192,.10)}
.ch-dot-green{fill:#6fae5e}.ch-dot-magenta{fill:#c06fc0}
.ch-bal-r{stroke:#d2655f;stroke-width:1.4}.ch-bal-r-dot{fill:#d2655f}.ch-bal-g{stroke:#5fae6f;stroke-width:1.4}.ch-bal-g-dot{fill:#5fae6f}
.ch-bal-b{stroke:#5f86d2;stroke-width:1.4}.ch-bal-b-dot{fill:#5f86d2}
.ch-bal-r-lab{fill:#d2655f;font-size:10px;font-family:var(--mono);font-weight:700}
.ch-bal-g-lab{fill:#5fae6f;font-size:10px;font-family:var(--mono);font-weight:700}
.ch-bal-b-lab{fill:#5f86d2;font-size:10px;font-family:var(--mono);font-weight:700}
.ch-lab-green{fill:#6fae5e;font-size:9.5px;font-family:var(--mono);opacity:.85}.ch-lab-magenta{fill:#c06fc0;font-size:9.5px;font-family:var(--mono);opacity:.85}
.ch-track{stroke:#58a6c9;stroke-width:1.2;opacity:.5;stroke-dasharray:2 2}.ch-track-ref{stroke:#58a6c9;stroke-width:.8;opacity:.35}
.ch-track-dot{fill:#58a6c9;opacity:.55}.ch-track-note{fill:#58a6c9;font-size:9px;font-family:var(--mono);opacity:.7}
.ch-norm-band{fill:rgba(111,174,94,.07);stroke:rgba(111,174,94,.28);stroke-width:.4}
.ch-alert{fill:#c9a227;font-size:10px;font-family:var(--mono);font-weight:700}
.ch-whisker{stroke:#5c5c62;stroke-width:1.1;opacity:.85}
.ch-de-ok{fill:#47663f}.ch-de-warn{fill:#8a7320}.ch-de-bad{fill:#c2564b}
text.ch-de-ok{fill:#6fae5e}text.ch-de-warn{fill:#c9a227}text.ch-de-bad{fill:#c2564b}
.ch-zone-ok{fill:rgba(111,174,94,.06)}.ch-zone-warn{fill:rgba(201,162,39,.05)}.ch-zone-bad{fill:rgba(194,86,75,.07)}
.ch-dot-hollow{fill:none;stroke:#c9a227;stroke-width:1}
.ch-sw{stroke:#000;stroke-width:.5}
.ch-off-lab{fill:#e8e8ea;font-size:11px;font-family:var(--mono)}
.ch-off-de{font-size:13px;font-family:var(--mono);font-weight:700}
"""
