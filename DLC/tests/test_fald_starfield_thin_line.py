"""CHARACTERIZATION (read-only, 2026-12-15): what the starfield's area rule (dlc.fald.starfield, the reference; the HLSL S0
mirrors it) makes of a THIN LINE vs a speck. Nothing here is a requirement on a new behaviour: the starfield works well
for the owner and none of its parameters or defaults change. If this test fails, a starfield parameter or the a_eff
rule moved — re-read the module docstring items 3-5 and decide on purpose.

The rule: a_eff = (sum_all - b n) / (peak_all - b) = the zone's lit area in FULL-resolution px^2 at the peak level above
the background; sparse = 1 - smoothstep(area_lo 40, area_hi 160, a_eff). So a 1-px line is judged by its LENGTH inside
one zone: up to 40 px it is a star (sparse 1), a zone-wide 80-px line (the PA32UCXR's 80 x 45-px zones) is still 74 %
star-like, and a 1-px line never reaches area_hi inside one 80 x 45 zone (that takes 160 px); a 2-px line across the zone
(160 px^2) is not a star at all. Measured on a full-resolution raster (scale 1) so a model pixel is a frame pixel."""
from __future__ import annotations

import numpy as np
import pytest

pytest.importorskip("scipy")
from dlc.fald.model import FaldModel, FaldParams  # noqa: E402
from dlc.fald.starfield import StarfieldParams, zone_plan  # noqa: E402


def test_starfield_area_rule_on_a_1px_line_vs_a_speck():
    m = FaldModel(FaldParams(width=960, height=540, cols=12, rows=12, scale=1, est_kind="exp", est_scale_mm=13.75,
                             est_phase_px=-20.6, tmin=1.5e-3))
    assert (m.cw, m.ch) == (80, 45)                                    # the PA32UCXR's zone size, at full resolution
    sp = StarfieldParams()
    assert (sp.area_lo, sp.area_hi) == (40.0, 160.0)                    # the shipped defaults (unchanged)
    zone = (200 // 45, 400 // 80)                                       # every shape below lies inside this one zone
    cases = {                                                           # name: (rows, cols) painted at 300 nits on black
        "speck 2x2": (slice(200, 202), slice(400, 402)),
        "1-px line, 40 px": (slice(200, 201), slice(400, 440)),
        "1-px line, zone-wide (80 px)": (slice(200, 201), slice(400, 480)),
        "1-px line, zone-tall (45 px)": (slice(180, 225), slice(410, 411)),
        "2-px line, zone-wide": (slice(200, 202), slice(400, 480)),
    }
    want = {                                                            # (a_eff px^2, sparse, speck-zone flag)
        "speck 2x2": (4.0, 1.0, True),
        "1-px line, 40 px": (40.0, 1.0, True),
        "1-px line, zone-wide (80 px)": (80.0, 1.0 - (3 * (1 / 3) ** 2 - 2 * (1 / 3) ** 3), True),   # 0.7407
        "1-px line, zone-tall (45 px)": (45.0, 1.0 - (3 * (5 / 120) ** 2 - 2 * (5 / 120) ** 3), True),
        "2-px line, zone-wide": (160.0, 0.0, False),
    }
    for name, (ys, xs) in cases.items():
        img = np.zeros((3, m.h, m.w))
        img[:, ys, xs] = 300.0
        p = zone_plan(m, img, sp)
        a, s, spk = want[name]
        assert p["a_eff"][zone] == pytest.approx(a, abs=1e-9), name
        assert p["sparse"][zone] == pytest.approx(s, abs=1e-12), name
        assert bool(p["spk"][zone]) is spk, name
