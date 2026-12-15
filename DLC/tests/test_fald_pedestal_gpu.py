"""The GPU-order twin's PEDESTAL COLOUR mode (pedMode 1): :meth:`dlc.fald.gpuemu.Emu.correct` against the reference
:mod:`dlc.fald.correct` (HLSL ``PedestalTerm`` / ``Correct``, shared/fald_shader.h).

pedMode 1 splits the pedestal term: the white part (the common-factor rule) keeps the correction's fade, the colour part
(adj_channel - adj_white) runs at ``chromaGain`` under the B_est fade x its own pixel-luminance fade chromaLo..chromaHi.
Until 2026-12-15 the twin asserted pedMode 0, so the UI's PEDESTAL COLOUR had no GPU-order reference."""
from __future__ import annotations

import numpy as np
import pytest

pytest.importorskip("scipy")
from dlc.fald.correct import correct_image, pedestal_adjust  # noqa: E402
from dlc.fald.export import export_panel_params  # noqa: E402
from dlc.fald.gpuemu import Emu, smoothstep  # noqa: E402
from dlc.fald.model import FaldModel, FaldParams  # noqa: E402
from dlc.fald.panelfile import read_panel_file  # noqa: E402

W8 = (0.305, 0.596, 0.099)
_M = np.array((0.756, 1.057, 1.366))
M_RGB = tuple(_M / float(np.dot(W8, _M)))           # bluer than white, sum(w * m) = 1 (test_fald_pedestal.py)
BASE = dict(width=960, height=540, cols=12, rows=12, est_kind="exp", est_scale_mm=13.75, est_phase_px=-20.6, tmin=1.5e-3)


def _pair(tmp_path, **kw):
    """(channel model, white model, panel dict of the channel export)."""
    mc = FaldModel(FaldParams(**BASE, tmin_rgb=M_RGB, ped_mode="channel", **kw))
    mw = FaldModel(FaldParams(**BASE, tmin_rgb=M_RGB, ped_mode="white", **kw))
    export_panel_params(mc, tmp_path / "ped.bin")
    o = read_panel_file(tmp_path / "ped.bin")
    assert o["hasPedColour"]
    return mc, mw, o


def _frame(img):
    return np.ascontiguousarray(np.repeat(np.repeat(img, 5, axis=1), 5, axis=2).transpose(1, 2, 0) / 80.0)


def _scene(m):
    """A dim grey surround, an 800-nit block (it leaks: pedestal subtraction nearby), a saturated dim red patch."""
    img = np.full((3, m.h, m.w), 2.0)
    img[:, 40:70, 80:110] = 800.0
    img[:, 20:40, 20:60] = np.array((3.0, 0.3, 0.1))[:, None, None]
    return img


def test_a_file_without_a_leak_colour_runs_mode_0_whatever_the_setting(tmp_path):
    m = FaldModel(FaldParams(**BASE))
    export_panel_params(m, tmp_path / "w.bin")
    o = read_panel_file(tmp_path / "w.bin")
    assert not o["hasPedColour"]
    e1, e0 = Emu(o, width=960, height=540, ped_mode=1), Emu(o, width=960, height=540, ped_mode=0)
    assert e1.pedMode == 0
    f = _frame(_scene(m))
    assert np.array_equal(e1.run(f)["out"], e0.run(f)["out"])


@pytest.mark.parametrize("kw", [dict(), dict(ped_chroma_gain=2.0, ped_chroma_lum_fade=(1.0, 8.0))])
def test_the_twins_colour_shift_matches_correct_image(tmp_path, kw):
    """End to end (two rounds, full resolution vs the model raster): channel - white on the twin = on correct_image."""
    mc, mw, o = _pair(tmp_path, **kw)
    img = _scene(mc)
    f = _frame(img)
    r1 = Emu(o, width=960, height=540, ped_mode=1).run(f, fp16_out=False)["req"]
    r0 = Emu(o, width=960, height=540, ped_mode=0).run(f, fp16_out=False)["req"]
    d_gpu = (r1 - r0)[:, 2::5, 2::5]
    d_py = correct_image(mc, img)["req"] - correct_image(mw, img)["req"]
    big = float(np.abs(d_py).max())
    assert big > 0.1, "the scene must move the colour part"
    assert float(np.abs(d_gpu - d_py).max()) < 0.03 * big           # measured 0.7 % / 1.7 % (the fields' discretisation)
    assert np.corrcoef(d_gpu.ravel(), d_py.ravel())[0, 1] > 0.9995


def _per_pixel(e, mc, img, bT, bE):
    """correct.py's per-pixel pedestal split on the twin's own drive (gain 1: the knee never acts)."""
    p = mc.p
    maxc = img.max(axis=0)
    s = np.minimum(maxc, e.white)
    drive = e.drive_of(s).astype(np.float64)
    tv = p.tmin_vec()[:, None, None]
    adj, _ = pedestal_adjust(e.white * drive[None] * tv - e.white * bT[None] * tv, img, "channel")
    adj_w, _ = pedestal_adjust(np.broadcast_to(e.white * drive * p.tmin - e.white * bT * p.tmin, img.shape), img, "white")
    wbest = smoothstep(p.fade_lo, p.fade_hi, bE)
    wfade = wbest * smoothstep(p.lum_fade_lo, p.lum_fade_hi, maxc)
    clo, chi = p.chroma_lum_fade()
    wchroma = wbest * smoothstep(clo, chi, maxc) if chi > clo else wbest
    term = adj_w * wfade + (adj - adj_w) * p.ped_chroma_gain * wchroma
    return np.maximum(img + term, 0.0), adj, adj_w


def _pixels():
    """Neutral and saturated pixels from 0.05 to 40 nit, against a context that leaks more (bT 3x the own drive) and less."""
    levels = np.geomspace(0.05, 40.0, 24)
    cols = [np.array((1.0, 1.0, 1.0)), np.array((1.0, 0.08, 0.02)), np.array((0.05, 0.1, 1.0)), np.array((0.1, 1.0, 0.1))]
    img = np.stack([np.outer(c, levels) for c in cols], axis=1)      # (3, 4, 24)
    return img


@pytest.mark.parametrize("kw", [dict(), dict(ped_chroma_gain=2.5, ped_chroma_lum_fade=(1.0, 8.0)),
                                dict(ped_chroma_gain=0.5, ped_chroma_lum_fade=(0.0, 0.0))])
def test_per_pixel_mode_1_is_correct_py_on_neutral_and_saturated_pixels(tmp_path, kw):
    mc, _, o = _pair(tmp_path, **kw)
    e = Emu(o, width=960, height=540, ped_mode=1)
    assert e.pedMode == 1 and e.chromaGain == pytest.approx(mc.p.ped_chroma_gain)
    img = _pixels()
    own = e.drive_of(np.minimum(img.max(axis=0), e.white)).astype(np.float64)
    for bT in (3.0 * own + 0.01, 0.3 * own):
        bE = np.full(bT.shape, 0.5)
        ones = np.ones(bT.shape)
        got = e.correct(img, bT, bE, ones, bE)[0]
        want, adj, adj_w = _per_pixel(e, mc, img, bT, bE)
        assert float(np.abs(adj - adj_w).max()) > 1e-4, "the case must have a colour part"
        assert np.allclose(got, want, rtol=2e-6, atol=1e-9)               # float32 CB words vs the float64 fit


def test_chroma_gain_and_fade_act_on_the_colour_part_only(tmp_path):
    img = _pixels()
    runs = {}
    for name, kw in (("g1", dict(ped_chroma_gain=1.0, ped_chroma_lum_fade=(1.0, 8.0))),
                     ("g3", dict(ped_chroma_gain=3.0, ped_chroma_lum_fade=(1.0, 8.0)))):
        _, _, o = _pair(tmp_path, **kw)
        e = Emu(o, width=960, height=540, ped_mode=1)
        bT = 3.0 * e.drive_of(np.minimum(img.max(axis=0), e.white)).astype(np.float64) + 0.01
        bE = np.full(bT.shape, 0.5)
        runs[name] = (e, e.correct(img, bT, bE, np.ones(bT.shape), bE)[0])
    e1, out1 = runs["g1"]
    _, out3 = runs["g3"]
    # the white rule alone (the same file read as pedMode 0)
    e0 = Emu(e1.o, width=960, height=540, ped_mode=0)
    bT = 3.0 * e0.drive_of(np.minimum(img.max(axis=0), e0.white)).astype(np.float64) + 0.01
    bE = np.full(bT.shape, 0.5)
    out0 = e0.correct(img, bT, bE, np.ones(bT.shape), bE)[0]
    maxc = img.max(axis=0)
    below, above = maxc < 1.0, maxc > 8.0
    assert below.any() and above.any()
    # below chromaLo the colour part is faded out: mode 1 = the white rule (where nothing floors to 0)
    ok = below & (out0.min(axis=0) > 0) & (out1.min(axis=0) > 0)
    assert ok.any() and np.allclose(out1[:, ok], out0[:, ok], rtol=1e-12, atol=1e-12)
    # the colour part scales linearly with chromaGain wherever no channel floors (out = img + white + gain * colour)
    nf = (out1.min(axis=0) > 0) & (out3.min(axis=0) > 0)
    c1, c3 = (out1 - out0)[:, nf], (out3 - out0)[:, nf]
    assert float(np.abs(c1).max()) > 1e-5
    assert np.allclose(c3, 3.0 * c1, rtol=1e-6, atol=1e-9)
