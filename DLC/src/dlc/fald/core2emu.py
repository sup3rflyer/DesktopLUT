"""The always-on core KC5: numpy GPU-order twin of shared/fald_core2.h on top of :class:`dlc.fald.gpuemu.Emu`.

The rule (KC5, round 5; DLC results/fald_principled_2026-10-22/PREREG_CORE5.md, float64 reference ``pcore5`` ``V5["KC5"]``):
C with
  alpha    near-field BRIGHTENING shrunk by a(G) = clamp(0.8 G / (G + 1.4) - 0.1, 0, 1) of the zone's geometric-mean level G
           (the 2026-09-12 dark-halo rows' measured / modelled ratio), raised by the level law a5 to 1 between 0.5 and 2 nit
           (smoothstep in ln G), Gaussian 0.7 zone, bilinear between zone centres;
  cap      per round on the fine grid: the headroom h = max(0, ln(0.9 c3) - ln P3) (P3 = the 3 x 3 node max of the node
           peaks, c3 = the 3 x 3 node min of the ceiling), A = min_n [h_n + s |x - n|_1 px] over the whole lattice
           (separable min-plus, x then y); ln g' = min(alpha max(ln g, 0), A) for g > 1.
Stateless: every run is a pure function of its frame. The shader's order is followed where it decides a value (bilinear
weights through Emu.sample_zone with the device's sub-texel fraction when ``subtexel_bits`` is set; the round-0 statistic
over every zone pixel; the cap's per-node step in float32); the reductions themselves are float64 here (the GPU's float32
tree differs by rounding only).
    out = CoreEmu(o, subtexel_bits=8, sampler="warp").run(frame, core=CoreState())
(The earlier rounds' twins — KC2c's zone deficit with a zone IIR, KC3's fine-grid deficit — went with their test modes on
2026-11-12; the C++ no longer has them.)

The DARK CAP (opt-in, a REFERENCE ONLY so far: ``CoreEmu(o, dark_cap=True)`` or ``flags=CORE_KC6``; shared/fald_core_mode.h
reserves the bit FALD_CORE2_DARK_CAP = 256 and the mode number 5 = KC6, which the C++ does NOT run yet — a host or DLL
that sends 5 runs as C). KC5 limits only brightening; darkening (g < 1) runs at full depth even in the low-alpha zones
(G below ~2 nit) where the calibration measured the model's halo too deep (1.34 x at 20 nit ... 3 x at 1 nit) — the
same rows alpha comes from. Over-deep darkening there prints a dark moat around dim text, stars and window borders. The
dark cap applies the SAME zone field to the darkening, symmetric to KC5's alpha on the brightening:
    ln g' = alpha_px ln g                                  for g < 1      (alpha_px = saturate(alpha_z bilinear))
    ln g' = min(alpha_px ln g, max(A, 0))                  for g > 1      (KC5, unchanged)
No cap field is applied to the darkening: A is the KNEE headroom (the brightest pixel's distance to the LCD ceiling), a
brightening-only quantity — and capping darkening next to bright objects would remove the halo compensation itself.
Where alpha_z = 1 (every zone of G >= 2 nit, a5) the dark cap is the identity, so lit content is KC5 bit for bit.
The HLSL it stands for (fald_shader.h CoreGain; KC5 bit for bit while bit 256 is clear — the early return is unchanged):
    float2 CoreGain(float2 g, float2 px) {
        if ((coreFlags & 3u) == 0u) return g;
        if (!(g.x > 1.0f)) {
            if ((coreFlags & 256u) == 0u || !(g.x < 1.0f)) return g;                    // KC5: darkening untouched
            g.x = exp(log(g.x) * saturate(coreZoneTex.SampleLevel(linearClamp, FineUV(px), 0).x));
            return g;
        }
        ... (KC5's brightening path, unchanged)
    }
"""
from __future__ import annotations

import math
from dataclasses import dataclass
from typing import Optional

import numpy as np

from .gpuemu import KNEE_CAP_TRUST, Emu, clamp_star, commit_temporal, trunc_half
from .starfield import StarfieldParams

CORE_ALPHA, CORE_FINE = 1, 8
# shared/fald_core2.cpp C1 / CX / CY: the brightening CAP on the fine grid; and the alpha law a5
CORE_CAP = 64
CORE_A5 = 128
CORE_KC5 = CORE_ALPHA | CORE_FINE | CORE_CAP | CORE_A5   # = 201 (shared/fald_core_mode.h FALD_CORE2_KC5)
# the dark cap (module docstring): RESERVED in shared/fald_core_mode.h (FALD_CORE2_DARK_CAP, mode 5), not in the HLSL yet
CORE_DARK_CAP = 256
CORE_KC6 = CORE_KC5 | CORE_DARK_CAP                      # = 457 (FALD_CORE2_KC6)


@dataclass
class CoreParams:
    mu_inf: float = 0.8
    L_h: float = 1.4
    z: float = 0.1
    kstart: float = 0.9
    beta: float = 4.0
    tau: float = math.log(3.0)
    sigma: float = 0.7
    cap_s: float = 0.10                 # FALD_CORE2_CAP_S: ln gain per 100 px
    a5_g0: float = 0.5                  # FALD_CORE2_A5_G0 / G1 (nit)
    a5_g1: float = 2.0


@dataclass
class CoreState:
    """The core is stateless; the object only says "the core runs" to :meth:`CoreEmu.run` (None = the layer without it)."""
    valid: bool = False


def gauss_zone(Z, sigma=0.7):
    """scipy gaussian_filter(Z, sigma, mode='nearest', truncate 4): radius 3 for 0.7 (the shader's direct 7 x 7)."""
    r = int(4.0 * sigma + 0.5)
    x = np.arange(-r, r + 1, dtype=np.float64)
    w = np.exp(-0.5 * x * x / (sigma * sigma)); w /= w.sum()
    Z = np.asarray(Z, np.float64)
    p = np.pad(Z, ((r, r), (0, 0)), mode="edge")
    a = sum(w[i] * p[i: i + Z.shape[0]] for i in range(2 * r + 1))
    p = np.pad(a, ((0, 0), (r, r)), mode="edge")
    return sum(w[i] * p[:, i: i + Z.shape[1]] for i in range(2 * r + 1))


def max3(Z):
    p = np.pad(Z, 1, mode="edge")
    out = np.full(Z.shape, -np.inf)
    for dy in range(3):
        for dx in range(3):
            out = np.maximum(out, p[dy: dy + Z.shape[0], dx: dx + Z.shape[1]])
    return out


def grad_mag(a):
    gy, gx = np.gradient(np.asarray(a, np.float64))
    return np.hypot(gy, gx)


class CoreEmu(Emu):
    """Emu + the core. ``flags`` 0 or ``core=None`` in run() = Emu.run exactly."""

    def __init__(self, o, flags: int = CORE_KC5, params: Optional[CoreParams] = None, dark_cap: bool = False, **kw):
        super().__init__(o, **kw)
        flags = int(flags) | (CORE_DARK_CAP if (dark_cap and int(flags)) else 0)
        if flags not in (0, CORE_KC5, CORE_KC6):
            raise ValueError(f"core flags {flags}: only KC5 ({CORE_KC5}), KC6 ({CORE_KC6}: KC5 + the dark cap, a reference "
                             f"the C++ does not run yet) or 0 (the core off) exist")
        self.flags = flags
        self.cp = params or CoreParams()

    # ---- the stat pass, round 0 (+)
    def core_stats(self, img):
        mc = img.max(axis=0)[self.oy: self.oy + self.latH, self.ox: self.ox + self.latW].astype(np.float64)
        if not self.fractional:
            b = mc.reshape(self.rows, self.ch, self.cols, self.cw)
            n = self.ch * self.cw
            P = np.minimum(b.max(axis=(1, 3)), self.white)
            M = b.sum(axis=(1, 3)) / n
            lnG = np.log(np.maximum(b, 0.05)).sum(axis=(1, 3)) / n
            return P, M, lnG
        P = np.zeros((self.rows, self.cols), dtype=np.float64)
        M = np.zeros((self.rows, self.cols), dtype=np.float64)
        lnG = np.zeros((self.rows, self.cols), dtype=np.float64)
        for r in range(self.rows):
            y0, y1 = self.y_edges[r], self.y_edges[r + 1]
            for c in range(self.cols):
                x0, x1 = self.x_edges[c], self.x_edges[c + 1]
                blk = mc[y0:y1, x0:x1]
                n = blk.size
                P[r, c] = min(float(blk.max()), self.white)
                M[r, c] = float(blk.sum()) / n
                lnG[r, c] = float(np.log(np.maximum(blk, 0.05)).sum()) / n
        return P, M, lnG

    def core_zone(self, P, M, lnG):
        """Z1 + Z2: the zone's alpha (with the level law a5), its Gaussian, the spread gate k (dumped; the cap does not use it)."""
        cp = self.cp
        lz = np.log(np.maximum(M, 0.05))
        G = np.exp(lnG)
        raw = np.clip(cp.mu_inf * G / (G + cp.L_h) - cp.z, 0.0, 1.0)
        t = np.clip((lnG - math.log(cp.a5_g0)) / (math.log(cp.a5_g1) - math.log(cp.a5_g0)), 0.0, 1.0)
        raw = raw + (1.0 - raw) * (t * t * (3.0 - 2.0 * t))
        alpha_z = np.clip(gauss_zone(raw, cp.sigma), 0.0, 1.0)
        k = np.exp(-(1.0 + cp.beta * np.maximum(grad_mag(lz) - cp.tau, 0.0)))
        return alpha_z, k, raw

    def node_axis(self, n_px, zones, edges):
        """The stat pass's nearest fine node per lattice pixel along one axis, CLAMPED INTO THE PIXEL'S OWN ZONE
        (shared/fald_shader.h, the zone sweep: t = (p + 0.5) * (zones * sub) / lat - 0.5 in float32, then
        clamp(floor(t + 0.5) - zone * sub, 0, sub - 1) + zone * sub). On an integer pitch the nearest node of a pixel is
        always inside its own zone; on a FRACTIONAL pitch (docs/fald-fractional-pitch.md) the zone edges are rounded
        (ZoneEdgeX / Y) and a pixel at a zone's border can be nearest to the neighbour's first node — the shader then
        counts it in its own zone's border node (the sweep group stores only its own zone's S x S nodes)."""
        S = self.sub
        f32 = np.float32
        t = ((np.arange(n_px, dtype=np.float32) + f32(0.5)) * f32(zones * S) / f32(n_px) - f32(0.5)).astype(np.float32)
        zone = np.searchsorted(np.asarray(edges), np.arange(n_px), side="right") - 1
        near = np.floor(t + f32(0.5)).astype(np.int64)                 # floor(t + 0.5f), float32
        return np.clip(near - zone * S, 0, S - 1) + zone * S

    def node_peaks(self, img):
        """per fine node the max of min(mc, white) over the pixels whose NEAREST node it is, clamped into the pixel's
        own zone (the stat pass, round 0; :meth:`node_axis`)"""
        S = self.sub
        mc = np.minimum(img.max(axis=0), self.white)[self.oy: self.oy + self.latH, self.ox: self.ox + self.latW]
        ny = self.node_axis(self.latH, self.rows, self.y_edges)
        nx = self.node_axis(self.latW, self.cols, self.x_edges)
        out = np.zeros((self.rows * S, self.cols * S))
        np.maximum.at(out, (ny[:, None].repeat(mc.shape[1], 1), nx[None, :].repeat(mc.shape[0], 0)), mc)
        return out

    # ---- the brightening cap (shared/fald_core2.cpp C1 / CX / CY; the study twin pcore5 V5["KC5"])
    def cap_steps(self):
        """the min-plus cost per node step (x, y): s / 100 x the node pitch in px, in the shader's float32 order"""
        f32 = np.float32
        sx = f32(f32(f32(self.cp.cap_s) * f32(0.01)) * f32(self.latW)) / f32(self.cols * self.sub)
        sy = f32(f32(f32(self.cp.cap_s) * f32(0.01)) * f32(self.latH)) / f32(self.rows * self.sub)
        return float(sx), float(sy)

    @staticmethod
    def minplus_l1(h, cx, cy):
        """min_n [h_n + cx |dx| + cy |dy|] over the whole lattice, x then y (the shader's forward / backward scans)"""
        def ax1(a, c, axis):
            n = a.shape[axis]
            i = np.arange(n, dtype=np.float64).reshape((1, n) if axis == 1 else (n, 1))
            fwd = np.minimum.accumulate(a - i * c, axis=axis) + i * c
            bwd = np.flip(np.minimum.accumulate(np.flip(a + i * c, axis=axis), axis=axis), axis=axis) - i * c
            return np.minimum(fwd, bwd)
        return ax1(ax1(np.asarray(h, np.float64), cx, 1), cy, 0)

    def cap_field(self, pn, cB):
        """C1 (the headroom h per node), then CX / CY (the min-plus scans, x then y) -> the cap A on the fine grid"""
        cp = self.cp
        cn = np.minimum(self.white * cB.astype(np.float64) / KNEE_CAP_TRUST, self.white)
        P3 = max3(pn)
        c3 = -max3(-cn)
        h = np.maximum(math.log(cp.kstart) + np.log(np.maximum(c3, 1e-9)) - np.log(np.maximum(P3, 1e-6)), 0.0)
        sx, sy = self.cap_steps()
        return self.minplus_l1(h, sx, sy)

    def core_gain(self, g, alpha_px, A_px):
        up = g > 1.0
        lg = np.log(np.where(up, g, 1.0))
        lg = lg * np.clip(alpha_px, 0.0, 1.0)
        lg = np.minimum(lg, np.maximum(A_px, 0.0))
        out = np.where(up, np.exp(lg), g)
        if self.flags & CORE_DARK_CAP:
            out = np.where(g < 1.0, self.dark_cap_gain(g, alpha_px), out)
        return out

    @staticmethod
    def dark_cap_gain(g, alpha_px):
        """The dark cap's darkening (module docstring): ln g' = saturate(alpha) ln g where g < 1, else g unchanged."""
        dn = g < 1.0
        lg = np.log(np.where(dn, g, 1.0)) * np.clip(alpha_px, 0.0, 1.0)
        return np.where(dn, np.exp(lg), g)

    def run(self, frame_scrgb, fp16_out=True, temporal=None, star: Optional[StarfieldParams] = None, refreshes: int = 1,
            core: Optional[CoreState] = None, new_content: bool = True):
        if not self.flags or core is None:
            return super().run(frame_scrgb, fp16_out=fp16_out, temporal=temporal, star=star, refreshes=refreshes,
                               new_content=new_content)
        img = self.panel_nits(frame_scrgb)
        star_out = None
        if star is not None:
            sp = clamp_star(star)
            src = img
            st_ = self.star_stat(src, sp)
            plan = self.star_plan(st_, sp)
            img, scale = self.balance(src, plan, sp)
            star_out = {"src": src, "stat": st_, "plan": plan, "scale": scale, "params": sp}
        if temporal is not None and hasattr(temporal, "advance"):
            temporal.advance(refreshes)
        d0, st0 = self.stat_drive(img)
        P, M, lnG = self.core_stats(img)
        alpha_z, k, alpha_raw = self.core_zone(P, M, lnG)
        alpha_px = self.sample_zone(alpha_z)
        pn = self.node_peaks(img)
        boost0, zones0, active0 = self.frame_boost(img)
        dT0, dE0 = temporal.pair(d0) if temporal is not None else (d0, d0)
        bT0, bE0 = self.fields(dT0, dE0, boost0)
        _, gB0 = self.gain(bT0, bE0)
        cB0 = self.ceil_est(bE0)
        A0 = self.cap_field(pn, cB0)
        sT, sE, g = self.sampled(bT0, bE0, gB0)
        g = self.core_gain(g, alpha_px, self.sample(A0))
        gc = self.sample(cB0.astype(np.float64)) if self.c15 else None
        cor0, _ = self.correct(img, sT, sE, g, gc)
        d1, st1 = self.stat_drive(cor0)
        boost1, zones1, active1 = self.frame_boost(cor0)
        dT1, dE1 = temporal.pair(d1) if temporal is not None else (d1, d1)
        bT1, bE1 = self.fields(dT1, dE1, boost1)
        graw1, gB1 = self.gain(bT1, bE1)
        cB1 = self.ceil_est(bE1)
        A1 = self.cap_field(pn, cB1)
        sT, sE, g = self.sampled(bT1, bE1, gB1)
        g = self.core_gain(g, alpha_px, self.sample(A1))
        gc = self.sample(cB1.astype(np.float64)) if self.c15 else None
        req, wfade = self.correct(img, sT, sE, g, gc)
        if temporal is not None:
            commit_temporal(temporal, d1, new_content)
        core.valid = True
        if fp16_out:
            out = trunc_half(self.nits_to_scrgb32(req))
        else:
            out = self.nits_to_scrgb(req)
        out = np.where(self.in_lattice[..., None], out, frame_scrgb.astype(out.dtype))
        return {"img": img, "req": req, "out": out, "out_nits": self.panel_nits(out.astype(np.float64)), "gain": gB1,
                "ceil_est": cB1, "drive0": d0, "drive1": d1, "star": star_out,
                "core": {"P": P, "M": M, "lnG": lnG, "alpha_raw": alpha_raw, "alpha_z": alpha_z, "k": k,
                         "A0": A0, "A1": A1, "D0": A0, "D1": A1, "node_peaks": pn}}
