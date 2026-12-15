"""The practical view of a measurement stage — what the DLC tab's charts show (stdlib only, like the fold).

Built for a person who acts on it, not for a benchmark (owner, 2026-10-15: "practical info over benchmark e-peen
info"; three-model review the same day). Everything is computed from the folded CIE points / grey rows of one stage:

* ``bands`` — error by LUMINANCE BAND, weighted by where content lives. With per-patch content weights (a
  content-sampled verify set) the band width is the weight share and every number is weighted; otherwise the
  width is the film-pixel share from the 2026-10-16 content survey (``results/practical_score_2026-10-16``:
  HDR live action = the owner's library + the HT Demos films, every film counted once, end credits excluded,
  41.9 / 29.3 / 22.8 / 3.8 / 2.2 % at < 1 / 1–10 / 10–100 / 100–203 / > 203 nit; SDR live action
  33.0 / 28.1 / 35.8 / 3.1 % at < 1 / 1–10 / 10–100 / > 100 nit) and patches inside a band count equally.
  Per band: mean / p95 ΔE, the signed mean lightness error, and the RMS lightness / chroma / hue error (what KIND
  of error: their squares split the band's mean squared ΔE).
* ``offset_L`` — the shared lightness offset above 1 nit: one number (often inside the meter's own accuracy),
  not a curve shape.
* ``hues`` — 12 sectors of the INTENDED colour's hue (sRGB-named): signed mean chroma / hue error, mean ΔE.
* ``worst`` — the misses that matter: ranked by content weight × ΔE (or band share × ΔE), described in words
  ("0.3 nit · red 75 %"), with the dominant error component; anchors / clamped / limits listed apart.
* ``limits`` — panel limits read off the greys: the brightest neutral (tint ≤ 1), the peak reached vs the target,
  the black floor, the white at 203 nit (HDR) or the top grey (SDR).
"""

from __future__ import annotations

import colorsys
import math
from typing import Any, Optional, Sequence

INF = float("inf")
HDR_BANDS = (("<1", 0.0, 1.0), ("1-10", 1.0, 10.0), ("10-100", 10.0, 100.0), ("100-203", 100.0, 203.0),
             (">203", 203.0, INF))
SDR_BANDS = (("<1", 0.0, 1.0), ("1-10", 1.0, 10.0), ("10-100", 10.0, 100.0), (">100", 100.0, INF))
SURVEY_SHARE = {"hdr": (0.419, 0.293, 0.228, 0.038, 0.022), "sdr": (0.330, 0.281, 0.358, 0.031)}
NEUTRAL_TINT = 1.0          # a grey whose tint is under this (metric units) reads neutral
TONE_Y_FLOOR = 0.5          # nits: below this, sub-nit quantization dominates relative % dY error
HUE_NAMES = ("red", "orange", "yellow", "lime", "green", "spring", "cyan", "azure", "blue", "violet",
             "magenta", "rose")
FAMILIES = (("R", "red"), ("Y", "yellow"), ("G", "green"), ("C", "cyan"), ("B", "blue"), ("M", "magenta"))
FAMILY_BINS_PER_DECADE = 2  # colour-by-level bins along log nits
FAMILY_MIN_BIN = 5          # adjacent bins merge until each holds this many patches
FAMILY_THIN = 8             # a family with fewer fresh patches is drawn faint: too few to show a trend
FAMILY_ZONES_OUT = ("clamped", "anchor", "peak")   # panel limits / anchors: not a calibration trend


def _f(v: Any) -> Optional[float]:
    if isinstance(v, bool) or not isinstance(v, (int, float)):
        return None
    return float(v) if math.isfinite(v) else None


def _r(v: Optional[float], nd: int = 3) -> Optional[float]:
    return None if v is None else round(v, nd)


def _median(vals: Sequence[float]) -> Optional[float]:
    if not vals:
        return None
    s = sorted(vals)
    m = len(s) // 2
    return s[m] if len(s) % 2 else 0.5 * (s[m - 1] + s[m])


def _wmean(pairs: Sequence[tuple[float, float]]) -> Optional[float]:
    tw = sum(w for _, w in pairs)
    return sum(v * w for v, w in pairs) / tw if tw > 0 else None


def _wrms(pairs: Sequence[tuple[float, float]]) -> Optional[float]:
    m = _wmean([(v * v, w) for v, w in pairs])
    return math.sqrt(m) if m is not None else None


def _wpct(pairs: Sequence[tuple[float, float]], q: float) -> Optional[float]:
    if not pairs:
        return None
    s = sorted(pairs)
    total = sum(w for _, w in s)
    if total <= 0:
        return None
    acc = 0.0
    for v, w in s:
        acc += w
        if acc >= q * total:
            return v
    return s[-1][0]


def band_of(nits: Optional[float], bands: Sequence[tuple]) -> Optional[int]:
    if nits is None:
        return None
    for i, (_, lo, hi) in enumerate(bands):
        if lo <= nits < hi:
            return i
    return len(bands) - 1


def signal_hue(sig: Optional[Sequence[float]]) -> tuple[Optional[int], float]:
    """(12-sector index of the intended colour's hue, its saturation 0..1); (None, 0) for a grey."""
    try:
        r, g, b = (max(0.0, min(1.0, float(c))) for c in sig[:3])  # type: ignore[index]
    except (TypeError, ValueError, IndexError):
        return None, 0.0
    h, s, _ = colorsys.rgb_to_hsv(r, g, b)
    if s < 0.08:
        return None, s
    return int(((h * 360.0 + 15.0) % 360.0) // 30.0), s


JNCD_UV = 0.004            # one just-noticeable colour difference in CIE 1976 u'v' (DisplayMate's yardstick)
P3_D65 = ((0.680, 0.320), (0.265, 0.690), (0.150, 0.060))


def xy_to_uv(x: Optional[float], y: Optional[float]) -> Optional[tuple[float, float]]:
    x, y = _f(x), _f(y)
    if x is None or y is None:
        return None
    d = -2.0 * x + 12.0 * y + 3.0
    return (4.0 * x / d, 9.0 * y / d) if d > 0 else None


def jncd(x: Optional[float], y: Optional[float], tx: Optional[float], ty: Optional[float]) -> Optional[float]:
    """The chromaticity miss in just-noticeable colour differences (u'v' distance / 0.004)."""
    a, b = xy_to_uv(x, y), xy_to_uv(tx, ty)
    if a is None or b is None:
        return None
    return math.hypot(a[0] - b[0], a[1] - b[1]) / JNCD_UV


def _area(poly: Sequence[tuple[float, float]]) -> float:
    s = 0.0
    for i in range(len(poly)):
        x0, y0 = poly[i]
        x1, y1 = poly[(i + 1) % len(poly)]
        s += x0 * y1 - x1 * y0
    return s / 2.0


def _clip(subject: list[tuple[float, float]], clipper: Sequence[tuple[float, float]]) -> list[tuple[float, float]]:
    """Sutherland–Hodgman: ``subject`` clipped by the convex polygon ``clipper`` (either winding)."""
    sign = 1.0 if _area(clipper) >= 0 else -1.0
    out = list(subject)
    for i in range(len(clipper)):
        a, b = clipper[i], clipper[(i + 1) % len(clipper)]
        inside = lambda p: sign * ((b[0] - a[0]) * (p[1] - a[1]) - (b[1] - a[1]) * (p[0] - a[0])) >= 0.0  # noqa: E731
        src, out = out, []
        for j in range(len(src)):
            p, q = src[j], src[(j + 1) % len(src)]
            if inside(q):
                if not inside(p):
                    out.append(_cross(p, q, a, b))
                out.append(q)
            elif inside(p):
                out.append(_cross(p, q, a, b))
        if not out:
            break
    return out


def _cross(p, q, a, b) -> tuple[float, float]:
    """Where segment p→q meets the line a→b."""
    dx, dy = q[0] - p[0], q[1] - p[1]
    ex, ey = b[0] - a[0], b[1] - a[1]
    den = dx * ey - dy * ex
    if den == 0:
        return q
    t = ((a[0] - p[0]) * ey - (a[1] - p[1]) * ex) / den
    return (p[0] + t * dx, p[1] + t * dy)


def coverage_uv(measured: Sequence[Sequence[float]], target: Sequence[Sequence[float]]) -> Optional[float]:
    """How much of the ``target`` gamut triangle the ``measured`` one covers, in % of the target's u'v' area
    (CIE 1976, as display reviews quote it)."""
    m = [xy_to_uv(*p[:2]) for p in measured]
    t = [xy_to_uv(*p[:2]) for p in target]
    if any(v is None for v in m + t):
        return None
    ta = abs(_area(t))
    if ta <= 0:
        return None
    return 100.0 * abs(_area(_clip(t, m))) / ta   # type: ignore[arg-type]


def tone_and_tint(grays: Sequence[dict], *, peak: Optional[float], black: Optional[float]) -> dict:
    """Two plain readouts from the fresh greys: the median tone error (%) in the darks (signal < 0.5) and the
    lights (above TONE_Y_FLOOR so sub-nit meter quantization cannot skew the summary), and how far the greys' tint
    wanders across the ramp (the largest tint difference between two greys at 1 nit or more, metric units —
    DisplayCAL's grey range). Greys at the panel's limits or below the noise floor are left out."""
    def usable(g: dict) -> bool:
        ty = _f(g.get("tY")) or _f(g.get("Y"))
        if ty is None or ty < TONE_Y_FLOOR:
            return False
        if peak is not None and ty > peak * 1.02:
            return False
        return not (black is not None and black > 0 and ty < 3.0 * black)
    use = [g for g in grays if not g.get("carried") and usable(g)]
    dark = [_f(g.get("dY")) for g in use if (_f(g.get("signal")) or 0.0) < 0.5 and _f(g.get("dY")) is not None]
    light = [_f(g.get("dY")) for g in use if (_f(g.get("signal")) or 0.0) >= 0.5 and _f(g.get("dY")) is not None]
    tints = [(_f(g.get("tw")), _f(g.get("tm"))) for g in use
             if (_f(g.get("tY")) or _f(g.get("Y")) or 0.0) >= 1.0 and _f(g.get("tw")) is not None and _f(g.get("tm")) is not None]
    spread = max((math.hypot(a[0] - b[0], a[1] - b[1]) for i, a in enumerate(tints) for b in tints[i + 1:]), default=None)
    return {"dark": _r(_median(dark), 2), "n_dark": len(dark),
            "light": _r(_median(light), 2), "n_light": len(light),
            "tint_spread": _r(spread, 3)}


def family_of(sig: Optional[Sequence[float]]) -> Optional[int]:
    """The intended colour's hue family — 0 red, 1 yellow, 2 green, 3 cyan, 4 blue, 5 magenta (60° each, centred
    on the primaries and secondaries); None for a grey."""
    try:
        r, g, b = (max(0.0, min(1.0, float(c))) for c in sig[:3])  # type: ignore[index]
    except (TypeError, ValueError, IndexError):
        return None
    h, s, _ = colorsys.rgb_to_hsv(r, g, b)
    if s < 0.08:
        return None
    return int(((h * 360.0 + 30.0) % 360.0) // 60.0)


def colour_by_level(pts: Sequence[dict], weights: Sequence[float]) -> list[dict]:
    """Each hue family's error along brightness: the lightness and the saturation component (metric units, 1 = just
    visible, signed: + brighter / + more saturated) and the hue rotation, binned at FAMILY_BINS_PER_DECADE bins
    per decade of target nits, weighted like the score. Panel limits and anchors are left out."""
    by: list[dict[int, list[tuple[dict, float]]]] = [{} for _ in FAMILIES]
    for p, w in zip(pts, weights):
        f = family_of(p.get("sig"))
        ty = _f(p.get("tY"))
        if f is None or ty is None or ty <= 0 or (p.get("zone") or "core") in FAMILY_ZONES_OUT:
            continue
        k = math.floor(math.log10(ty) * FAMILY_BINS_PER_DECADE)
        by[f].setdefault(k, []).append((p, w))
    total = sum(weights) or 1.0
    out = []
    for f, (key, name) in enumerate(FAMILIES):
        bins = by[f]
        n = sum(len(v) for v in bins.values())
        fam_w = sum(w for v in bins.values() for _, w in v)
        # Adjacent bins merge until each holds FAMILY_MIN_BIN patches: one patch is a reading, not a level.
        groups: list[list[tuple[dict, float]]] = []
        cur: list[tuple[dict, float]] = []
        for k in sorted(bins):
            cur += bins[k]
            if len(cur) >= FAMILY_MIN_BIN:
                groups.append(cur)
                cur = []
        if cur:
            if groups:
                groups[-1] += cur
            else:
                groups.append(cur)
        points = []
        for rows in groups:
            wsum = sum(w for _, w in rows)
            ws = [(w if wsum > 0 else 1.0) for _, w in rows]   # weightless rows (anchors' kin) count equally
            def mean(key_: str) -> Optional[float]:
                return _wmean([(_f(p.get(key_)), w) for (p, _), w in zip(rows, ws) if _f(p.get(key_)) is not None])
            logs = _wmean([(math.log10(_f(p["tY"])), w) for (p, _), w in zip(rows, ws)])
            points.append({"Y": _r(10.0 ** logs if logs is not None else None, 4), "n": len(rows),
                           "L": _r(mean("L")), "C": _r(mean("C")), "H": _r(mean("H")),
                           "dY": _r(mean("dY"), 2), "de": _r(mean("de"))})
        out.append({"key": key, "name": name, "n": n, "w": _r(fam_w / total, 4), "thin": n < FAMILY_THIN,
                    "points": points})
    return out


def describe(p: dict, hdr: bool) -> str:
    """'0.3 nit · red 75 %' / '412 nit · grey' — what the patch IS, in words a person can place."""
    ty = _f(p.get("tY"))
    nits = "—" if ty is None else (f"{ty:.0f}" if ty >= 100 else f"{ty:.1f}" if ty >= 1 else
                                   f"{ty:.2f}" if ty >= 0.1 else f"{ty:.3f}")
    sector, sat = signal_hue(p.get("sig"))
    what = "grey" if sector is None else f"{HUE_NAMES[sector]} {round(sat * 100 / 5) * 5:.0f} %"
    return f"{nits} nit · {what}"


def _weight(p: dict, band: int, counts: Sequence[int], shares: Sequence[float], weighted: bool) -> float:
    if weighted:
        return _f(p.get("w")) or 0.0
    return shares[band] / counts[band] if counts[band] else 0.0


def summarize(points: Sequence[dict], grays: Sequence[dict], *, hdr: bool,
              target_peak: Optional[float] = None, black_floor: Optional[float] = None) -> dict:
    """The practical view of one stage's FRESH points (carried ones belong to an earlier stage)."""
    bands = HDR_BANDS if hdr else SDR_BANDS
    pts = [p for p in points if not p.get("carried") and _f(p.get("de")) is not None and _f(p.get("tY")) is not None]
    weighted = any(_f(p.get("w")) is not None for p in pts)
    if weighted:
        pts = [p for p in pts if _f(p.get("w")) is not None]
    idx = [band_of(_f(p["tY"]), bands) for p in pts]
    counts = [sum(1 for i in idx if i == b) for b in range(len(bands))]
    prior = SURVEY_SHARE["hdr" if hdr else "sdr"]
    total_w = sum(_f(p.get("w")) or 0.0 for p in pts) if weighted else 1.0
    band_rows = []
    for b, (label, lo, hi) in enumerate(bands):
        mine = [(p, _weight(p, b, counts, prior, weighted)) for p, i in zip(pts, idx) if i == b]
        share = (sum(w for _, w in mine) / total_w if total_w > 0 else 0.0) if weighted else prior[b]
        de = [(_f(p["de"]), w) for p, w in mine]
        band_rows.append({
            "label": label, "lo": lo, "hi": None if hi == INF else hi, "share": _r(share, 4), "n": len(mine),
            "mean": _r(_wmean(de)), "p95": _r(_wpct(de, 0.95)),
            "L": _r(_wmean([(_f(p.get("L")) or 0.0, w) for p, w in mine])),
            "Lr": _r(_wrms([(_f(p.get("L")) or 0.0, w) for p, w in mine])),
            "C": _r(_wrms([(_f(p.get("C")) or 0.0, w) for p, w in mine])),
            "H": _r(_wrms([(_f(p.get("H")) or 0.0, w) for p, w in mine])),
        })
    covered = [r for r in band_rows if r["n"] and r["mean"] is not None]
    cov_share = sum(r["share"] or 0.0 for r in covered)
    score = (sum((r["share"] or 0.0) * r["mean"] for r in covered) / cov_share) if cov_share > 0 else None
    bright = [(_f(p.get("L")) or 0.0, _weight(p, i, counts, prior, weighted))
              for p, i in zip(pts, idx) if (_f(p["tY"]) or 0.0) >= 1.0 and _f(p.get("L")) is not None]

    # hue sectors (intended colour)
    hues = []
    for s in range(12):
        mine = []
        for p, i in zip(pts, idx):
            sector, _ = signal_hue(p.get("sig"))
            if sector == s:
                mine.append((p, _weight(p, i, counts, prior, weighted)))
        if not mine:
            hues.append({"sector": s, "name": HUE_NAMES[s], "n": 0})
            continue
        hues.append({"sector": s, "name": HUE_NAMES[s], "n": len(mine),
                     "w": _r(sum(w for _, w in mine) / (total_w if weighted and total_w > 0 else 1.0), 4),
                     "de": _r(_wmean([(_f(p["de"]), w) for p, w in mine])),
                     "C": _r(_wmean([(_f(p.get("C")) or 0.0, w) for p, w in mine])),
                     "H": _r(_wmean([(_f(p.get("H")) or 0.0, w) for p, w in mine]))})

    # the misses that matter
    rows = []
    for p, i in zip(pts, idx):
        e = _f(p["de"])
        w = _weight(p, i, counts, prior, weighted)
        comps = {k: abs(_f(p.get(k)) or 0.0) for k in ("L", "C", "H")}
        sector, _ = signal_hue(p.get("sig"))
        hval = _f(p.get("H"))
        # Which neighbour the hue turns toward (+ H turns toward the next sector on the wheel).
        hue_to = (HUE_NAMES[(sector + (1 if hval > 0 else 11)) % 12]
                  if sector is not None and hval is not None and abs(hval) >= 0.05 else None)
        rows.append({"desc": describe(p, hdr), "de": _r(e), "impact": _r(e * w, 5), "w": _r(w, 5),
                     "comp": max(comps, key=comps.get) if any(comps.values()) else None,
                     "L": _r(_f(p.get("L"))), "C": _r(_f(p.get("C"))), "H": _r(hval), "hue_to": hue_to,
                     "zone": p.get("zone") or "core", "dY": _r(_f(p.get("dY")), 1),
                     "sc": p.get("lsc") or p.get("sc"), "mc": p.get("lmc") or p.get("mc"), "label": p.get("label")})
    impact_total = sum(r["impact"] or 0.0 for r in rows if r["zone"] == "core")
    main = sorted((r for r in rows if r["zone"] == "core"), key=lambda r: r["impact"] or 0.0, reverse=True)[:12]
    apart = sorted((r for r in rows if r["zone"] != "core"), key=lambda r: r["de"] or 0.0, reverse=True)[:6]

    # panel limits from the greys
    fresh = [g for g in grays if not g.get("carried") and _f(g.get("Y")) is not None]
    neutral = [g for g in fresh if _f(g.get("tw")) is not None and _f(g.get("tm")) is not None
               and math.hypot(g["tw"], g["tm"]) <= NEUTRAL_TINT and (_f(g.get("Y")) or 0) >= 1.0]
    top = max(fresh, key=lambda g: g["Y"], default=None)
    ref = 203.0 if hdr else None
    white = None
    if fresh:
        if hdr:
            cand = [g for g in fresh if _f(g.get("tY")) is not None]
            white = min(cand, key=lambda g: abs(math.log(max(g["tY"], 1e-6) / ref)), default=None)
        else:
            white = top
    limits = {
        "peak": _r(_f(top["Y"]), 1) if top else None,
        "target_peak": _r(_f(target_peak), 1),
        "neutral_peak": _r(max((_f(g["Y"]) for g in neutral), default=None), 1),
        # The black: DLC's floor, else the darkest near-black grey (signal under 5 %) — never a mid grey that happens
        # to be the darkest one measured.
        "black": _r(_f(black_floor) if _f(black_floor) is not None else
                    (min((_f(g["Y"]) for g in fresh
                          if (_f(g["Y"]) or 0) > 0 and (_f(g.get("signal")) if _f(g.get("signal")) is not None else 1.0) < 0.05),
                         default=None)), 5),
        "white": None if not white else {
            "Y": _r(_f(white.get("Y")), 1), "tY": _r(_f(white.get("tY")), 1), "de": _r(_f(white.get("de"))),
            "cct": _r(_f(white.get("cct")), 0), "duv": _r(_f(white.get("duv")), 4),
            "tw": _r(_f(white.get("tw")), 2), "tm": _r(_f(white.get("tm")), 2), "dY": _r(_f(white.get("dY")), 2)},
    }
    families = colour_by_level(pts, [_weight(p, i, counts, prior, weighted) for p, i in zip(pts, idx)])
    return {"weighting": "content" if weighted else "survey", "bands": band_rows, "score": _r(score),
            "coverage": _r(cov_share, 4), "offset_L": _r(_wmean(bright)), "n": len(pts),
            "hues": hues, "worst": main, "worst_apart": apart, "impact_total": _r(impact_total, 5),
            "limits": limits, "families": families,
            "tone": tone_and_tint(grays, peak=limits["peak"], black=limits["black"])}
