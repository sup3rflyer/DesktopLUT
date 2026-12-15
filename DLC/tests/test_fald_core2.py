"""The always-on core's GPU-order twin (dlc.fald.core2emu), offline: the stat pass's node mapping on a fractional zone pitch,
and the opt-in DARK CAP reference (KC6, not run by the C++ yet: shared/fald_core_mode.h reserves it).

The WARP replay of the real shaders is tests/test_fald_core2_warp.py (opt-in)."""
from __future__ import annotations

import numpy as np
import pytest

pytest.importorskip("scipy")
from dlc.fald.core2emu import CORE_DARK_CAP, CORE_KC5, CORE_KC6, CoreEmu, CoreState  # noqa: E402
from dlc.fald.export import export_panel_params  # noqa: E402
from dlc.fald.model import FaldModel, FaldParams  # noqa: E402
from dlc.fald.panelfile import read_panel_file  # noqa: E402

f32 = np.float32


def _model():
    return FaldModel(FaldParams(width=960, height=540, cols=12, rows=12, est_kind="exp", est_scale_mm=13.75,
                                est_phase_px=-20.6, tmin=1.5e-3))


@pytest.fixture(scope="module")
def panels(tmp_path_factory):
    d = tmp_path_factory.mktemp("core2")
    m = _model()
    export_panel_params(m, d / "int.bin")
    export_panel_params(m, d / "frac.bin", frame=(1001, 547))      # 83.42 x 45.58-px zones: a fractional pitch
    return read_panel_file(d / "int.bin"), read_panel_file(d / "frac.bin")


# ------------------------------------------------------------------------------------------------ node peaks
def _hlsl_nodes(lat, zones, sub, edges):
    """The zone sweep's node mapping, pixel by pixel in float32 scalars (shared/fald_shader.h: the pixel's NEAREST fine
    node, clamp(floor(t + 0.5) - zone * sub, 0, sub - 1), t = ((p + 0.5) * (zones * sub)) / lat - 0.5)."""
    out = np.empty(lat, dtype=np.int64)
    for z in range(zones):
        for p in range(edges[z], edges[z + 1]):
            t = f32(f32(f32(f32(p) + f32(0.5)) * f32(zones * sub)) / f32(lat)) - f32(0.5)
            out[p] = min(max(int(np.floor(f32(t + f32(0.5)))) - z * sub, 0), sub - 1) + z * sub
    return out


def test_node_mapping_is_the_shaders_own_zone_clamp_on_a_fractional_pitch(panels):
    _, o = panels
    e = CoreEmu(o, width=1001, height=547)
    assert e.fractional and e.latW == 1001 and e.latH == 547
    assert np.array_equal(e.node_axis(e.latW, e.cols, e.x_edges), _hlsl_nodes(e.latW, e.cols, e.sub, e.x_edges))
    assert np.array_equal(e.node_axis(e.latH, e.rows, e.y_edges), _hlsl_nodes(e.latH, e.rows, e.sub, e.y_edges))


def test_node_peaks_match_a_per_zone_sweep_on_a_fractional_pitch(panels):
    _, o = panels
    e = CoreEmu(o, width=1001, height=547)
    rng = np.random.default_rng(7)
    img = rng.gamma(0.4, 60.0, size=(3, 547, 1001))
    got = e.node_peaks(img)
    S = e.sub
    mc = np.minimum(img.max(axis=0), e.white)
    nx = _hlsl_nodes(e.latW, e.cols, S, e.x_edges)
    ny = _hlsl_nodes(e.latH, e.rows, S, e.y_edges)
    want = np.zeros((e.rows * S, e.cols * S))
    for r in range(e.rows):                                       # each zone's group stores only its own S x S nodes
        for c in range(e.cols):
            ys, xs = slice(e.y_edges[r], e.y_edges[r + 1]), slice(e.x_edges[c], e.x_edges[c + 1])
            blk, by, bx = mc[ys, xs], ny[ys], nx[xs]
            assert by.min() >= r * S and by.max() < (r + 1) * S and bx.min() >= c * S and bx.max() < (c + 1) * S
            np.maximum.at(want, (by[:, None].repeat(blk.shape[1], 1), bx[None, :].repeat(blk.shape[0], 0)), blk)
    assert np.array_equal(got, want)


def test_the_own_zone_clamp_never_binds_finding():
    """Audit 2 (2026-12) said the twin clamped the nearest node only to the whole grid. It does now clamp into the pixel's
    own zone like the HLSL, but the clamp is defensive: the sweep's zone of a pixel, ZoneEdgeX's, is floor((2x + 1) cols /
    (2 lat)) — exactly floor(nearest node / sub) — and float32 cannot cross a node boundary at lattice sizes (the nearest
    non-integer quotient is >= 0.5 / lat from one, far above half an ulp). A sweep of lattices, integer and fractional:
    the own-zone and whole-grid clamps give the same node everywhere."""
    for lat in (37, 101, 547, 1001, 1440, 2160, 2560, 3440, 3840):
        x = np.arange(lat)
        for zones in (1, 5, 7, 12, 24, 48, 64):
            edges = [(2 * c * lat + zones - 1) // (2 * zones) for c in range(zones + 1)]
            zone = np.searchsorted(edges, x, side="right") - 1
            assert np.array_equal(zone, ((2 * x + 1) * zones) // (2 * lat))
            for sub in (1, 3, 8, 16):
                t = ((x.astype(f32) + f32(0.5)) * f32(zones * sub) / f32(lat) - f32(0.5)).astype(f32)
                near = np.floor(t + f32(0.5)).astype(np.int64)
                own = np.clip(near - zone * sub, 0, sub - 1) + zone * sub
                assert np.array_equal(own, np.clip(near, 0, zones * sub - 1)), (lat, zones, sub)


# ------------------------------------------------------------------------------------------------ the dark cap (KC6)
def test_dark_cap_flags_and_gain_law(panels):
    o, _ = panels
    assert CORE_KC6 == CORE_KC5 | CORE_DARK_CAP == 457
    assert CoreEmu(o, width=960, height=540, dark_cap=True).flags == CORE_KC6
    assert CoreEmu(o, width=960, height=540, flags=0, dark_cap=True).flags == 0        # the core off stays off
    with pytest.raises(ValueError):
        CoreEmu(o, width=960, height=540, flags=CORE_DARK_CAP)
    g = np.array([0.25, 0.5, 0.9, 1.0, 1.5, 3.0])
    for a in (0.0, 0.3, 1.0):
        alpha = np.full(g.shape, a)
        d = CoreEmu.dark_cap_gain(g, alpha)
        assert np.array_equal(d[g >= 1.0], g[g >= 1.0])                                 # brightening: not this rule's
        assert np.allclose(d[g < 1.0], g[g < 1.0] ** a, rtol=1e-12)                      # ln g' = alpha ln g
    assert np.array_equal(CoreEmu.dark_cap_gain(g, np.ones(g.shape)), g)                # alpha 1: the identity, bit for bit
    e5, e6 = CoreEmu(o, width=960, height=540), CoreEmu(o, width=960, height=540, dark_cap=True)
    alpha, A = np.array([0.4] * 6), np.array([0.2] * 6)
    k5, k6 = e5.core_gain(g, alpha, A), e6.core_gain(g, alpha, A)
    assert np.array_equal(k5[g >= 1.0], k6[g >= 1.0]) and np.array_equal(k5[g < 1.0], g[g < 1.0])
    assert np.all(k6[g < 1.0] > g[g < 1.0]) and np.all(k6[g < 1.0] < 1.0)


def _line_scene(bg):
    n = np.full((540, 960), bg)
    n[268:272, 300:660] = 300.0                                    # a bright stroke (text-like), 4 px
    return n, np.repeat((n / 80.0)[..., None], 3, axis=2)


def test_dark_cap_is_kc5_bit_for_bit_on_lit_content(panels):
    o, _ = panels
    _, f = _line_scene(5.0)                                        # every zone's G >= 2 nit: alpha_z = 1
    r5 = CoreEmu(o, width=960, height=540).run(f, core=CoreState())
    r6 = CoreEmu(o, width=960, height=540, dark_cap=True).run(f, core=CoreState())
    assert float(r6["core"]["alpha_z"].min()) == 1.0
    assert np.array_equal(r5["out"], r6["out"])


def test_dark_cap_makes_the_moat_around_a_stroke_on_a_dim_surround_shallower(panels):
    """The synthetic dark moat: a 300-nit stroke on a 0.8-nit surround (alpha_z ~0.4 there). KC5 darkens the surround
    next to the stroke at full depth; the dark cap shrinks that darkening by the zone's alpha. Measured on this panel
    (2026-12-15): moat depth 0.77 % -> 0.63 %, mean darkening -19 %; the effect is small because the pixel-luminance fade
    (0.5..5 nit) already holds most of the darkening off below ~1 nit."""
    o, _ = panels
    n, f = _line_scene(0.8)
    r5 = CoreEmu(o, width=960, height=540).run(f, fp16_out=False, core=CoreState())
    r6 = CoreEmu(o, width=960, height=540, dark_cap=True).run(f, fp16_out=False, core=CoreState())
    a5 = r5["out_nits"][1] / r5["img"][1]
    a6 = r6["out_nits"][1] / r6["img"][1]
    bg = n == 0.8
    d5, d6 = (1.0 - a5[bg]).clip(0.0), (1.0 - a6[bg]).clip(0.0)
    assert d5.max() > 0.005, "the scene must have a moat under KC5"
    assert d6.max() < 0.9 * d5.max() and d6.mean() < 0.9 * d5.mean()
    # never meaningfully darker than KC5 (round 1's statistic reads the capped frame: a few 1e-4 of second-order movement)
    dark = bg & (a5 < 1.0)
    assert float((a6 - a5)[dark].min()) > -5e-4
