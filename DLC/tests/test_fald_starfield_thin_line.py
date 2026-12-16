"""Starfield balancing, rule v2 ("Light & Elastic" step 2): UI strokes are no stars.

v1 (2026-09-19) judged a zone by the lit area INSIDE it alone, so a 1-px line of a few hundred nits across an 80 x 45 px zone
(80 px^2) scored star-like and was pulled down to x0.28-0.33, zone by zone. v2's cross-run probe walks the feature through the
zone's brightest pixel, across zone borders: a run longer than 2 x star_span(area_hi) is a line. Stars keep v1's numbers.

Full resolution (scale 1): strokes thinner than the reference's 5-px raster are the point. Out / in on the shape's own pixels."""
from __future__ import annotations

import numpy as np
import pytest

pytest.importorskip("scipy")
from dlc.fald.model import FaldModel, FaldParams  # noqa: E402
from dlc.fald.starfield import StarfieldParams, balance_image, star_span, zone_plan  # noqa: E402

CW, CH = 80, 45                                   # the PA32UCXR's zone size
Y, X = 6 * CH, 6 * CW                             # the top-left corner of the middle zone (6, 6)


@pytest.fixture(scope="module")
def model():
    m = FaldModel(FaldParams(width=13 * CW, height=13 * CH, cols=13, rows=13, scale=1, est_kind="exp", est_scale_mm=13.75,
                             est_phase_px=-20.6, tmin=1.5e-3))
    assert (m.cw, m.ch) == (CW, CH)
    return m


def scene(model, rects, nits=1000.0):
    """A 2 x 2 px star of 80-400 nits in every zone but the middle 5 x 5 (the target comes from them), and the shape under test
    in the middle. Returns the (3, h, w) image and the shape's pixel mask."""
    rng = np.random.default_rng(7)
    g = np.zeros((model.h, model.w))
    for r in range(13):
        for c in range(13):
            if 4 <= r < 9 and 4 <= c < 9:
                continue
            y, x = r * CH + rng.integers(4, CH - 6), c * CW + rng.integers(4, CW - 6)
            g[y:y + 2, x:x + 2] = np.exp(rng.uniform(np.log(80.0), np.log(400.0)))
    shape = np.zeros_like(g, dtype=bool)
    for y, x, h, w in rects:
        g[y:y + h, x:x + w] = nits
        shape[y:y + h, x:x + w] = True
    return np.repeat(g[None], 3, axis=0), shape


def border(y, x, h, w):
    return [(y, x, 1, w), (y + h - 1, x, 1, w), (y, x, h, 1), (y, x + w - 1, h, 1)]


STROKES = {
    "1-px line through 3 zones": [(Y + 20, X - 80, 1, 240)],
    "1-px line ending in an 8-px stub": [(Y + 20, X - 100, 1, 108)],        # the stub alone is 8 px^2 in its zone
    "1-px vertical line through 4 zones": [(Y - 60, X + 30, 180, 1)],
    "2-px line through 3 zones": [(Y + 20, X - 80, 2, 240)],
    "window border": border(Y - 20, X - 60, 100, 200),
    "window border along the zone borders": border(Y, X, 90, 160),
    "24-px dash": [(Y + 20, X + 20, 1, 24)],                                 # 2 x span: exactly a line
}


@pytest.mark.parametrize("name", list(STROKES))
@pytest.mark.parametrize("nits", [150.0, 400.0, 1000.0])
def test_ui_strokes_stay_bit_identical(model, name, nits):
    img, shape = scene(model, STROKES[name], nits)
    out = balance_image(model, img, StarfieldParams())
    assert np.array_equal(out["img"][:, shape], img[:, shape]) and out["scale"][shape].min() == 1.0
    assert out["scale"][~shape].min() < 0.9                                  # the star field around it is balanced all the same


@pytest.mark.parametrize("name, rects, want", [
    ("2x2 star", [(Y + 20, X + 40, 2, 2)], 0.2604),
    ("6x6 star on a zone corner", [(Y - 3, X - 3, 6, 6)], 0.2614),
    ("10x10 highlight", [(Y + 15, X + 35, 10, 10)], 0.5076),
])
def test_stars_balance_as_in_v1(model, name, rects, want):
    """``want`` = v1's own numbers for these scenes (git 70f37eb): the probe changes nothing for a star."""
    img, shape = scene(model, rects)
    out = balance_image(model, img, StarfieldParams())
    r = out["scale"][shape]
    assert r.min() == pytest.approx(want, abs=1e-3) and r.max() - r.min() < 2e-3, name


def test_a_dash_shorter_than_a_line_fades_out_of_the_rule(model):
    """Between span (12 px at area_hi 160) and 2 x span the line term rises smoothly: a 16-px dash is still mostly a star."""
    r = []
    for w in (12, 16, 18, 20, 22, 24):
        img, shape = scene(model, [(Y + 20, X + 20, 1, w)])
        r.append(float(balance_image(model, img, StarfieldParams())["scale"][shape].min()))
    assert r[0] == pytest.approx(0.26, abs=0.01) and r[1] == pytest.approx(0.37, abs=0.01) and r[-1] == 1.0
    assert all(b > a for a, b in zip(r, r[1:]))


def test_the_probe_reads_length_size_and_ownership(model):
    sp = StarfieldParams()
    zone = (6, 6)
    assert star_span(sp.area_hi) == 12
    cases = {                                     # (rects, a_eff inside the zone, run_h, run_v, area, line term, gate)
        "speck 2x2": ([(Y + 20, X + 40, 2, 2)], 4.0, 2, 2, 4.0, 0.0, 1.0),
        "stub: 8 px of a 108-px line": ([(Y + 20, X - 100, 1, 108)], 8.0, 25 + 7, 1, None, 1.0, 0.0),
        "zone-wide 1-px line": ([(Y + 20, X, 1, 80)], 80.0, 25, 1, 80.0, 1.0, 0.0),
        "10x10 across the left border": ([(Y + 15, X - 4, 10, 10)], 60.0, 10, 10, 0.78539816 * 100.0, 0.0, 1.0),
        "16x16 across the corner": ([(Y - 8, X - 8, 16, 16)], 64.0, 16, 16, 0.78539816 * 256.0, None, 0.0),   # 201 px^2: no star
    }
    for name, (rects, a_eff, h, v, area, line, gate) in cases.items():
        p = zone_plan(model, scene(model, rects)[0], sp)
        assert p["a_eff"][zone] == pytest.approx(a_eff, abs=1e-9), name
        assert (p["run_h"][zone], p["run_v"][zone]) == (h, v), name
        if area is not None:
            assert p["area"][zone] == pytest.approx(area, abs=1e-9), name
        if line is not None:
            assert p["line"][zone] == pytest.approx(line, abs=1e-12), name
        assert p["gate"][zone] == pytest.approx(gate, abs=1e-12) and bool(p["spk"][zone]) is (gate > 0.0), name
    # a run that leads into something more than twice as bright is that zone's feature: neither its length nor its size counts here
    g = scene(model, [(Y + 20, X + 40, 1, 40)], 300.0)[0]
    g[:, Y + 20, X + CW:X + 2 * CW] = 1000.0
    p = zone_plan(model, g, sp)
    assert p["line"][zone] == 0.0 and p["area"][zone] == p["a_eff"][zone] == pytest.approx(40.0)
