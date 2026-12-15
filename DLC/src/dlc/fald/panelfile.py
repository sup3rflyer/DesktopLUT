"""Reader of the FALD panel file (``*.bin``, written by :mod:`dlc.fald.export`) — the C++ reader
``ParseFaldPanelParams`` / ``LoadFaldPanelParams`` (shared/fald_panel.cpp, the one reader both the overlay and the DWM
hook run) re-implemented word for word, including its defaults and refusals, so offline tools and tests see exactly
what the GPU sees. Also ``cb()`` = the words ``FillCB`` derives from the header.

Two readings: the default one keeps the older Python leniency on non-finite words; ``strict_runtime=True`` refuses
everything the C++ runtime refuses — a non-finite header word, a non-finite table entry, word 28 outside 0..16, bad
FLD5 zone-statistic words — with the C++ refusal words. Both read FLD1-FLD5 (FLD5 = the P10 context statistic, run by
the shaders since 2026-12-15). Every runtime file DLC writes (:func:`dlc.fald.export.export_panel_params`) is read back that way."""
from __future__ import annotations

import math
from pathlib import Path

import numpy as np

MAGIC1, MAGIC2, MAGIC3, MAGIC4, MAGIC5 = 0x464C4431, 0x464C4432, 0x464C4433, 0x464C4434, 0x464C4435
STAT_AREA, STAT_CTXPOW = 0, 1     # FLD5 word 42 (P10 context statistic; every older file: area)
BOOST_MAX_STEPS = 24         # src/fald.h FALD_BOOST_MAX_STEPS
BOOST_RULE_DIM, BOOST_RULE_MEAN = 0, 1   # FLD4 word 53 / CB word 72 (src/fald.h FALD_BOOST_RULE_*)
LATTICE_MAX_PX = 65535       # shared/fald_panel.h FALD_LATTICE_MAX_PX (word 31 packs 16 bits per axis)
f32 = np.float32


def boost_zone_threshold(lo: float, zones_total: int) -> int:
    """C++ ``FaldBoostZoneThreshold``: the first non-black zone COUNT at which a step with lower edge ``lo`` (the
    file's float32 zone fraction) applies — the GPU looks the boost up by count. N / Z >= lo <=> N >= lo · Z; the
    tolerance keeps an edge that IS a zone count (38 / 2304 through float32) at that count."""
    z = float(zones_total)
    return max(0, int(math.ceil(float(lo) * z - (1e-3 + 1e-6 * z))))


def boost_of_count(o: dict, active_zones: int) -> np.float32:
    """C++ ``FaldBoostOfCount`` / HLSL pass 1a: the LED boost of a frame with ``active_zones`` non-black zones
    (1.0 without a LUT). Equals ``FaldModel.boost_of_fraction(active_zones / zones)`` of the exported fit."""
    b = f32(1.0)
    if not o.get("hasBoost"):
        return b
    zones = o["cols"] * o["rows"]
    for lo, val in o["boostLut"]:
        if active_zones < boost_zone_threshold(lo, zones):
            break
        b = f32(val)
    return b


def _finite(*xs) -> bool:
    return all(bool(np.isfinite(x)) for x in xs)


def read_panel_file(path, strict_runtime: bool = False) -> dict:
    """Parse a panel file into a dict of the C++ ``FaldPanelParams`` fields (float32 where the C++ stores
    float) plus ``curve`` / ``kTrue`` (sub, sub, 2rT+1, 2cT+1) / ``kEst`` and ``notes`` (defaults applied).
    Raises ``ValueError`` with the C++ refusal reason.

    ``strict_runtime`` = refuse what the C++ runtime (shared/fald_panel.cpp ``ParseFaldPanelParams``) refuses on top of
    the default reading: non-finite fade words 26/27
    (the C++ then keeps its defaults, as here), word 28 non-finite or outside 0..16, non-finite pixel-luminance fade
    words, a non-finite header word (white, channel shares, curve ends, gain clamp, tmin, A0, drive floor, the phase
    words) and a non-finite entry in any table. The FLD5 words 42-47 are checked the same way in both readings."""
    buf = Path(path).read_bytes()
    notes: list[str] = []
    if len(buf) < 128:
        raise ValueError("params file too short")
    u = np.frombuffer(buf[: (len(buf) // 4) * 4], dtype="<u4")
    fl = np.frombuffer(buf[: (len(buf) // 4) * 4], dtype="<f4")
    if u[0] not in (MAGIC1, MAGIC2, MAGIC3, MAGIC4, MAGIC5):
        raise ValueError("bad magic (expected FLD1, FLD2, FLD3, FLD4 or FLD5)" if strict_runtime else "bad magic")
    hb = {MAGIC1: 128, MAGIC2: 160, MAGIC3: 192, MAGIC4: 416, MAGIC5: 416}[int(u[0])]
    if len(buf) < hb:
        raise ValueError("params file too short for its header")
    long_header = u[0] in (MAGIC3, MAGIC4, MAGIC5)     # pedestal block optional (zero = none) + transfer words
    o: dict = {"magic": {MAGIC1: "FLD1", MAGIC2: "FLD2", MAGIC3: "FLD3", MAGIC4: "FLD4", MAGIC5: "FLD5"}[int(u[0])]}
    o["statKind"] = STAT_AREA                          # the P10 context statistic: FLD5 words 42-46 (below)
    o["ctxM0"], o["ctxGLit"], o["ctxFloor"], o["ctxEps"] = f32(0.0), f32(0.0), f32(0.0), f32(0.05)
    for k, i in (("cols", 1), ("rows", 2), ("sub", 3), ("cellW", 4), ("cellH", 5), ("originX", 6), ("originY", 7),
                 ("reachTrueC", 8), ("reachTrueR", 9), ("reachEstC", 10), ("reachEstR", 11), ("curveN", 12)):
        o[k] = int(u[i])
    for k, i in (("white", 13), ("tmin", 14), ("area0", 15), ("wR", 16), ("wG", 17), ("wB", 18), ("gainMin", 19),
                 ("gainMax", 20), ("driveFloor", 21), ("curveLogMin", 22), ("curveLogMax", 23), ("estPhasePx", 24),
                 ("estPhasePy", 25)):
        o[k] = f32(fl[i])
    # defaults (fald.h)
    o["fadeLo"], o["fadeHi"] = f32(0.004), f32(0.03)
    o["gainSmoothCells"] = f32(0.35)
    o["lumFadeLo"], o["lumFadeHi"] = f32(0.5), f32(5.0)
    o["pedRGB"] = [f32(1), f32(1), f32(1)]
    o["chromaGain"], o["chromaLo"], o["chromaHi"] = f32(1.0), f32(-1.0), f32(-1.0)
    o["hasPedColour"] = False
    o["transfer"], o["sdrGamma"], o["hasTransfer"] = 0, f32(0.0), False
    o["hasBoost"], o["boostN"], o["boostLut"] = False, 0, []
    o["boostLitNits"], o["boostLitFrac"], o["boostDimNits"], o["boostDimFrac"] = f32(0.35), f32(0.0), f32(0.011), f32(0.19)
    o["boostRule"], o["boostMeanGamma"], o["boostMeanThresh"] = BOOST_RULE_DIM, f32(0.62), f32(0.0693)
    if fl[27] > 0 and fl[27] > fl[26] and (not strict_runtime or _finite(fl[26], fl[27])):
        o["fadeLo"], o["fadeHi"] = f32(fl[26]), f32(fl[27])
    else:
        notes.append(f"words 26/27 ({fl[26]}, {fl[27]}) -> DEFAULT fade 0.004/0.03")
    if u[28] != 0:
        if strict_runtime and not (_finite(fl[28]) and 0.0 <= fl[28] <= 16.0):
            raise ValueError("implausible gain_smooth_cells word")
        o["gainSmoothCells"] = f32(fl[28])
    else:
        notes.append("word 28 zero -> DEFAULT gain smooth 0.35")
    if u[29] != 0 or u[30] != 0:
        if fl[30] > fl[29] and fl[29] >= 0 and (not strict_runtime or _finite(fl[29], fl[30])):
            o["lumFadeLo"], o["lumFadeHi"] = f32(fl[29]), f32(fl[30])
        else:
            raise ValueError("implausible lum_fade words")
    else:
        notes.append("words 29/30 zero -> DEFAULT lum fade 0.5/5")
    ped = (u[0] == MAGIC2) or (long_header and bool(u[32] or u[33] or u[34] or u[35]))
    if ped:
        o["pedRGB"] = [f32(fl[32]), f32(fl[33]), f32(fl[34])]
        o["hasPedColour"] = True
        o["pedModeFile"] = int(u[35])
        if u[36] != 0:
            o["chromaGain"] = f32(fl[36])
            if not (0.0 < o["chromaGain"] <= 100.0):
                raise ValueError("implausible pedestal chroma gain")
            if (u[37] == 0 and u[38] == 0) or (fl[38] > fl[37] >= 0.0 and (not strict_runtime or _finite(fl[37], fl[38]))):
                o["chromaLo"], o["chromaHi"] = f32(fl[37]), f32(fl[38])
            else:
                raise ValueError("implausible pedestal chroma fade words")
        lum = float(o["wR"]) * float(o["pedRGB"][0]) + float(o["wG"]) * float(o["pedRGB"][1]) + float(o["wB"]) * float(o["pedRGB"][2])
        if (not all(0.0 <= float(m) <= 8.0 for m in o["pedRGB"])) or not (0.9 < lum < 1.1) or o["pedModeFile"] > 1:
            raise ValueError("implausible pedestal colour words")
    if long_header:
        o["hasTransfer"] = True
        o["transfer"] = int(u[40])
        if o["transfer"] == 1:
            o["sdrGamma"] = f32(fl[41])
            if not (1.0 <= o["sdrGamma"] <= 4.0):
                raise ValueError("implausible sdr_gamma")
        elif o["transfer"] != 0:
            raise ValueError("unknown transfer")
        if u[0] != MAGIC5:
            o["reserved42_47"] = [int(x) for x in u[42:48]]
    if u[0] == MAGIC5:                                 # words 42-46: the zone statistic (P10); FLD5 exists only for it
        kind = int(u[42])
        if kind != STAT_CTXPOW:
            raise ValueError("unknown zone statistic")
        m0, g, flr, eps = (f32(fl[i]) for i in (43, 44, 45, 46))
        # eps >= 1e-4: a denormal would flush to zero on the GPU (ln 0) while the twin kept it; word 47 reserved zero
        if not (m0 > 0.0 and np.isfinite(m0)) or not (0.0 <= g <= 1.0) or not (0.0 <= flr <= 1.0) \
                or not (1e-4 <= eps <= 10.0) or int(u[47]) != 0:
            raise ValueError("implausible context-statistic words")
        o["statKind"], o["ctxM0"], o["ctxGLit"], o["ctxFloor"], o["ctxEps"] = kind, m0, g, flr, eps
    if u[0] in (MAGIC4, MAGIC5):                       # words 48-103: the black-frame LED boost block
        n = int(u[48])
        if n > BOOST_MAX_STEPS:
            raise ValueError("implausible boost step count")
        if n > 0:
            lit_n, lit_f, dim_n, dim_f = (f32(fl[i]) for i in (49, 50, 51, 52))
            if not (0.0 <= lit_n <= 10000.0 and 0.0 <= dim_n <= 10000.0 and 0.0 <= lit_f < 1.0 and 0.0 <= dim_f < 1.0):
                raise ValueError("implausible boost activation words")
            rule = int(u[53])                          # 0 = LIT-or-DIM (reserved = zero before C12b), 1 = LIT-or-MEAN
            if rule > BOOST_RULE_MEAN:
                raise ValueError("unknown boost zone rule")
            if rule == BOOST_RULE_MEAN:
                mg, mt = f32(fl[54]), f32(fl[55])
                if not (0.0 < mg <= 4.0) or not (mt > 0.0 and np.isfinite(mt)):
                    raise ValueError("implausible boost mean-rule words")
            lut = []
            for i in range(n):
                lo, val = f32(fl[56 + 2 * i]), f32(fl[57 + 2 * i])
                if not (0.0 <= lo <= 1.0) or (i > 0 and not lo > lut[-1][0]) or not (0.25 <= val <= 4.0):   # FALD_BOOST_STEP_MIN..MAX
                    raise ValueError("implausible boost LUT words")
                lut.append((lo, val))
            o["hasBoost"], o["boostN"], o["boostLut"] = True, n, lut
            o["boostLitNits"], o["boostLitFrac"], o["boostDimNits"], o["boostDimFrac"] = lit_n, lit_f, dim_n, dim_f
            o["boostRule"] = rule
            if rule == BOOST_RULE_MEAN:                # kind 0: words 54/55 are ignored (the defaults stay, unused)
                o["boostMeanGamma"], o["boostMeanThresh"] = mg, mt
        o["words53_55"] = [int(x) for x in u[53:56]]   # raw: zone rule kind, mean gamma, mean thresh (all zero = legacy)
    # word 31: the lattice EXTENT of a fractional zone pitch (words 4/5 = 0; docs/fald-fractional-pitch.md), else 0 —
    # C++ ParseFaldPanelParams, rule for rule (a zero cell word WITHOUT an extent is the implausible header it always was)
    ext = int(u[31])
    o["extentWord"] = ext
    no_lattice = (o["cellW"] == 0 or o["cellH"] == 0) and ext == 0
    if (o["cols"] == 0 or o["rows"] == 0 or o["sub"] == 0 or o["sub"] > 16 or no_lattice
            or o["curveN"] < 16 or o["curveN"] > 16384 or o["white"] <= 0 or o["cols"] > 512 or o["rows"] > 512
            or max(o["reachTrueC"], o["reachTrueR"], o["reachEstC"], o["reachEstR"]) > 64
            or not (o["curveLogMax"] > o["curveLogMin"]) or not (o["gainMin"] > 0 and o["gainMin"] <= o["gainMax"])
            or not (o["tmin"] >= 0) or not (o["area0"] > 0) or not (o["driveFloor"] >= 0)
            or (strict_runtime and not _finite(o["white"], o["wR"], o["wG"], o["wB"], o["curveLogMin"], o["curveLogMax"],
                                               o["gainMin"], o["gainMax"], o["tmin"], o["area0"], o["driveFloor"],
                                               o["estPhasePx"], o["estPhasePy"]))):
        raise ValueError("implausible header")
    if ext == 0:                                       # whole-pixel cells (every file before 2026-10-19)
        lw, lh = o["cols"] * o["cellW"], o["rows"] * o["cellH"]
        if lw > LATTICE_MAX_PX or lh > LATTICE_MAX_PX:
            raise ValueError("implausible lattice words (a lattice of more than 65535 px)")
    else:                                              # the extent: a rational pitch; cellW / cellH = the WIDEST zone
        if o["cellW"] != 0 or o["cellH"] != 0:
            raise ValueError("implausible lattice words (cell size words 4/5 and an extent word 31 together)")
        lw, lh = ext & 0xFFFF, ext >> 16
        if lw < o["cols"] or lh < o["rows"]:
            raise ValueError("implausible lattice words (an extent of fewer pixels than zones)")
        o["cellW"], o["cellH"] = -(-lw // o["cols"]), -(-lh // o["rows"])
    o["latW"], o["latH"] = lw, lh
    o["fractional"] = lw % o["cols"] != 0 or lh % o["rows"] != 0
    S = o["sub"]
    nT = S * S * (2 * o["reachTrueR"] + 1) * (2 * o["reachTrueC"] + 1)
    nE = S * S * (2 * o["reachEstR"] + 1) * (2 * o["reachEstC"] + 1)
    need = hb + 4 * (o["curveN"] + nT + nE)
    if len(buf) != need:
        raise ValueError(f"size mismatch {len(buf)} vs {need}")
    p = np.frombuffer(buf, dtype="<f4", offset=hb)
    o["curve"] = p[: o["curveN"]].copy()
    o["kTrue"] = p[o["curveN"]: o["curveN"] + nT].reshape(S, S, 2 * o["reachTrueR"] + 1, 2 * o["reachTrueC"] + 1).copy()
    o["kEst"] = p[o["curveN"] + nT:].reshape(S, S, 2 * o["reachEstR"] + 1, 2 * o["reachEstC"] + 1).copy()
    if strict_runtime:
        for name, key in (("curve", "curve"), ("kTrue", "kTrue"), ("kEst", "kEst")):
            if not bool(np.all(np.isfinite(o[key]))):
                raise ValueError(f"non-finite value in {name} table")
    o["header_bytes"] = hb
    o["file_bytes"] = len(buf)
    o["notes"] = notes
    return o


def read_dump_meta(path) -> dict[str, str]:
    """``fald_dump.txt`` (src/fald.cpp DumpFields; the hook's dump writes the same file) as {first word of a line: the rest of the line}. ``path`` = the file
    or the dump directory."""
    p = Path(path)
    if p.is_dir():
        p = p / "fald_dump.txt"
    out: dict[str, str] = {}
    for line in p.read_text(encoding="utf-8", errors="replace").splitlines():
        key, _, rest = line.strip().partition(" ")
        if key and key not in out:
            out[key] = rest.strip()
    return out


def dump_zone_rule_reason(panel: dict, dump_meta: dict) -> str | None:
    """Did the exe that wrote this dump apply the panel file's boost ZONE RULE? A file whose FLD4 word 53 says rule 1
    (LIT-or-MEAN, work guide C12b) loads fine on a DesktopLUT build from before C12b — that loader never looked at the
    then-reserved word — and the layer silently counts zones by the LEGACY LIT-or-DIM rule: every ON frame on black gets
    the wrong boost and nothing refuses. Such a build writes no ``boost_rule`` line. ``panel`` = :func:`read_panel_file`,
    ``dump_meta`` = :func:`read_dump_meta`. None = consistent (or nothing to check: no boost LUT / the legacy rule)."""
    if not panel.get("hasBoost") or int(panel.get("boostRule", BOOST_RULE_DIM)) != BOOST_RULE_MEAN:
        return None
    if "boost_rule" not in dump_meta:
        return ("the panel file asks for boost zone rule 1 (LIT-or-MEAN) but the dump has no `boost_rule` line: it was written "
                "by a DesktopLUT build from before C12b (2026-09-20), which ignores the word and silently applies the legacy "
                "LIT-or-DIM rule — restart DesktopLUT on a C12b build before trusting any ON read / dump compare")
    try:
        rule = int(dump_meta["boost_rule"].split()[0])
    except (ValueError, IndexError):
        return f"the dump's `boost_rule` line is unreadable: {dump_meta['boost_rule']!r}"
    if rule != BOOST_RULE_MEAN:
        return f"the panel file asks for boost zone rule 1 (LIT-or-MEAN) but the dump reports boost_rule {rule}: the layer ran another panel file / rule"
    for key, name in (("boost_mean_gamma", "boostMeanGamma"), ("boost_mean_thresh", "boostMeanThresh")):
        try:
            got = float(dump_meta[key].split()[0])
        except (KeyError, ValueError, IndexError):
            return f"the dump reports boost_rule 1 but no readable `{key}` line"
        want = float(panel[name])
        if abs(got - want) > 1e-4 * max(abs(want), 1e-6) + 1e-7:            # the dump prints 6 significant digits
            return f"the dump's {key} {got:g} is not the panel file's {want:g}: the layer ran another panel file"
    return None


def cb(o: dict, ped_mode_setting: int = 0) -> dict:
    """The derived constant-buffer words (fald.cpp FillCB) the shader actually receives."""
    c = dict(o)
    c["gainSmoothFine"] = f32(o["gainSmoothCells"] * f32(o["sub"]))
    c["pedMode"] = 1 if (ped_mode_setting == 1 and o["hasPedColour"]) else 0
    c["tminRGB"] = [f32(o["tmin"] * x) for x in o["pedRGB"]]
    c["chromaLoCB"] = o["lumFadeLo"] if o["chromaLo"] < 0 else o["chromaLo"]
    c["chromaHiCB"] = o["lumFadeHi"] if o["chromaHi"] < 0 else o["chromaHi"]
    # black-frame LED boost: CB word 34 (step count, 0 = no term) and the t12 buffer ((first zone count, boost) pairs)
    c["boostNCB"] = o["boostN"] if o.get("hasBoost") else 0
    # CB words 72-74 (the zone rule; read only when word 34 != 0)
    c["boostRuleCB"], c["boostMeanGammaCB"], c["boostMeanThreshCB"] = o.get("boostRule", 0), o.get("boostMeanGamma", f32(0.62)), o.get("boostMeanThresh", f32(0.0693))
    c["boostLutCounts"] = [(f32(boost_zone_threshold(lo, o["cols"] * o["rows"])), val) for lo, val in o.get("boostLut", [])]
    # CB words 76 / 77: the zone lattice's extent (cols * cellW / rows * cellH for an integer pitch)
    c["latWCB"], c["latHCB"] = o["latW"], o["latH"]
    # CB words 80-84: FLD5 P10 zone statistic (0 = area law; 1 = ctxpow)
    c["statKindCB"] = int(o.get("statKind", STAT_AREA))
    c["ctxM0CB"] = f32(o.get("ctxM0", 0.0))
    c["ctxGLitCB"] = f32(o.get("ctxGLit", 0.0))
    c["ctxFloorCB"] = f32(o.get("ctxFloor", 0.0))
    c["ctxEpsCB"] = f32(o.get("ctxEps", 0.05))
    return c
