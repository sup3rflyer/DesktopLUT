"""Thread layout of the FALD conv / boost passes (shared/fald_shader.h) and their C++ dispatch sites.

Layout only — the per-output arithmetic is pinned by the mirror tests (test_fald_boost_gpu.py, test_fald_temporal.py) and
was checked bit for bit against the previous layout on hardware and WARP (2026-09-22, 8 lattices from 1x1 to 96x54,
sub 1..16). What can drift silently is the group size: the HLSL literal, the index arithmetic and the C++ grid must agree,
or cells go unwritten (grid too small) or the conv writes outside its lattice row (index too large).

Also the guard the shader tests lacked: the HLSL moved from src/ to shared/ in e7f542f and every test that read it had
been skipping itself ("C++ tree not next to DLC") ever since. With the C++ tree present, a missing shader now FAILS.
"""
import re
from pathlib import Path

import pytest

_ROOT = Path(__file__).resolve().parents[2]
_SHADER = _ROOT / "shared" / "fald_shader.h"
_OVERLAY = _ROOT / "src" / "fald.cpp"
_HOOK = _ROOT / "dwm_hook" / "hook_fald.cpp"
_CPP_TREE = _OVERLAY.exists()

pytestmark = pytest.mark.skipif(not _CPP_TREE, reason="DesktopLUT C++ tree not next to DLC")


def _part(src: str, name: str) -> str:
    m = re.search(name + r' = R"\((.*?)\)";', src, re.S)
    assert m, f"{name} not found in {_SHADER.name}"
    return m.group(1)


def test_the_shader_is_where_the_mirror_tests_look():
    assert _SHADER.exists(), f"{_SHADER} missing while the C++ tree is present: the FALD shader tests would skip themselves"
    assert not (_ROOT / "src" / "fald_shader.h").exists(), "two copies of the FALD shader"


def test_conv_group_size_agrees_between_hlsl_and_cpp():
    src = _SHADER.read_text(encoding="utf-8")
    conv = _part(src, "g_faldConvSource")
    threads = re.search(r"\[numthreads\((\d+), 1, 1\)\]", conv)
    assert threads, "conv pass: expected a 1-D [numthreads(N, 1, 1)] group"
    n = int(threads.group(1))
    assert f"uint cell = gid.x * {n}u + tid.x;" in conv                       # the index uses the same N
    assert "if (cell >= cols * rows) return;" in conv                          # the grid's tail stays idle
    assert f"static const unsigned int FALD_CONV_THREADS = {n}u;" in src       # the C++ sizes its grid from the same N
    assert "return (cols * rows + FALD_CONV_THREADS - 1u) / FALD_CONV_THREADS;" in src
    assert n % 64 == 0, "keep conv groups a multiple of 64 (a full AMD wave, two NVIDIA warps)"


def test_conv_group_is_one_sub_offset_group_and_the_fine_texel_matches_the_kernel_slice():
    """2026-10-22 (fald/core-speed): a thread computes FALD_CONV_SO = S consecutive sub-offsets so = g * S + s of one cell,
    the group index g = gid.y; the C++ compiles the pass once per S (g_faldConvSoDefine, S = 1 / 2 / 4 / 8) and dispatches
    FaldConvGroups(sub, S) groups in y. so = (fy % sub) * sub + (fx % sub) must hold for the texel written, or the wrong
    kernel slice fills it."""
    src = _SHADER.read_text(encoding="utf-8")
    conv = _part(src, "g_faldConvSource")
    assert "#define FALD_CONV_SO 1" in conv                                      # the default when no variant define precedes it
    assert "uint g = gid.y;" in conv
    assert "int cx = (int)(cell % cols), cy = (int)(cell / cols);" in conv
    assert "uint so = g * FALD_CONV_SO + s2;" in conv and "if (so < sub * sub) {" in conv
    assert "uint fx = (uint)cx * sub + so % sub, fy = (uint)cy * sub + so / sub;" in conv
    assert "bTrueOut[uint2(fx, fy)] = accT[s2];" in conv and "bEstOut[uint2(fx, fy)] = accE[s2];" in conv
    # the kernel row of group g at tap row j: the row's first float is (g * H + j + R) * stride, stride = FaldConvRowStride
    assert "ConvRow(driveTex, kTrue, kTrue4, cx, cy - j, (g * Ht + (uint)(j + RR)) * strideT, RC, i0, i1, accT);" in conv
    assert "ConvRow(driveEstTex, kEst, kEst4, cx, cy - j2, (g * He + (uint)(j2 + ER)) * strideE, EC, e0, e1, accE);" in conv
    assert "uint strideT = 4u + ((Wt * FALD_CONV_SO + 3u) & ~3u);" in conv       # = the C++ FaldConvRowStride below
    assert "uint strideE = 4u + ((We * FALD_CONV_SO + 3u) & ~3u);" in conv
    panel_cpp = (_ROOT / "shared" / "fald_panel.cpp").read_text(encoding="utf-8")
    assert "unsigned int FaldConvRowStride(unsigned int Wt, unsigned int S) { return 4u + ((Wt * S + 3u) & ~3u); }" in panel_cpp
    assert "unsigned int FaldConvGroups(unsigned int sub, unsigned int S) { return (sub * sub + S - 1u) / S; }" in panel_cpp
    # the four variants the hosts compile, their defines and S
    assert 'static const unsigned int FALD_CONV_SO_VARIANTS = 4u;' in src
    for v, S in enumerate((1, 2, 4, 8)):
        assert f'"#define FALD_CONV_SO {S}\\n"' in src
    assert "inline unsigned int FaldConvSoOf(unsigned int variant) { return 1u << (variant < FALD_CONV_SO_VARIANTS ? variant : 0u); }" in src


def test_conv_sums_exactly_the_on_lattice_taps_in_ascending_order():
    """The reference (the pre-2026-09-22 loop): j, then i, ascending over -R..R, skipping taps whose source cell
    sx = cx - i, sy = cy - j lies off the lattice. The clamped ranges must be exactly those taps, narrowed to the row's
    non-zero taps (the header's lo / hi: a +0 term adds nothing to a non-negative sum), and every variant of ConvRow must
    add them in that order per accumulator (the loads in flight, the adds one after the other)."""
    conv = _part(_SHADER.read_text(encoding="utf-8"), "g_faldConvSource")
    for lo, hi in (("int i0 = max(-RC, cx - (int)cols + 1), i1 = min(RC, cx);", "int j0 = max(-RR, cy - (int)rows + 1), j1 = min(RR, cy);"),
                   ("int e0 = max(-EC, cx - (int)cols + 1), e1 = min(EC, cx);", "int f0 = max(-ER, cy - (int)rows + 1), f1 = min(ER, cy);")):
        assert lo in conv and hi in conv
    assert "[loop] for (int j = j0; j <= j1; j++)" in conv and "[loop] for (int j2 = f0; j2 <= f1; j2++)" in conv
    row = conv[conv.index("void ConvRow("): conv.index("[numthreads(")]
    assert "i0 = max(i0, asint(head.x) - RC); i1 = min(i1, asint(head.y) - RC);" in row
    assert "uint rowBase = rowHead + 4u;" in row
    # S = 1: the 2026-09-22 loop — four taps' loads in flight, the adds one after the other, then the tail
    assert "uint kb = rowBase + (uint)RC;" in row
    assert "acc[0] += d0 * k0; acc[0] += d1 * k1; acc[0] += d2 * k2; acc[0] += d3 * k3;" in row
    assert "float d0 = dmap.Load(int3(cx - i, sy, 0)),     d1 = dmap.Load(int3(cx - i - 1, sy, 0));" in row
    assert "float k0 = kt[kb + (uint)i], k1 = kt[kb + (uint)(i + 1)], k2 = kt[kb + (uint)(i + 2)], k3 = kt[kb + (uint)(i + 3)];" in row
    assert "[loop] for (; i <= i1; i++) acc[0] += dmap.Load(int3(cx - i, sy, 0)) * kt[kb + (uint)i];" in row
    # S = 2: a float4 = taps i, i + 1 of both sub-offsets; an odd first tap takes the pair's second half
    assert "acc[0] += d0 * k.x; acc[1] += d0 * k.y; acc[0] += d1 * k.z; acc[1] += d1 * k.w;" in row
    assert "acc[0] += d * k.z; acc[1] += d * k.w;" in row
    # S = 4 / 8: one drive load feeds every accumulator, taps ascending
    assert "acc[0] += d0 * ka.x; acc[1] += d0 * ka.y; acc[2] += d0 * ka.z; acc[3] += d0 * ka.w;" in row
    assert "acc[0] += d1 * kb.x; acc[1] += d1 * kb.y; acc[2] += d1 * kb.z; acc[3] += d1 * kb.w;" in row
    assert "acc[4] += d * kb.x; acc[5] += d * kb.y; acc[6] += d * kb.z; acc[7] += d * kb.w;" in row
    # the clamp reproduces the skipped taps exactly, for every cell of small and odd lattices
    for cols in (1, 3, 8, 48):
        for R in (0, 1, 6, 17, 64):
            for cx in range(cols):
                ref = [i for i in range(-R, R + 1) if 0 <= cx - i < cols]
                assert ref == list(range(max(-R, cx - cols + 1), min(R, cx) + 1))


@pytest.mark.parametrize("path", [_OVERLAY, _HOOK], ids=["overlay", "hook"])
def test_both_paths_dispatch_the_conv_grid_the_shader_expects(path):
    c = path.read_text(encoding="utf-8")
    body = re.search(r"static void RunConv\(.*?\n\}", c, re.S).group(0)
    v = "r" if path == _OVERLAY else "m"
    assert f"Dispatch(FaldConvGroupsX(p.cols, p.rows), FaldConvGroups(p.sub, FaldConvSoOf({v}->convVariant)), 1);" in body
    assert body.count("Dispatch(") == 1
    assert "CSSetShaderResources(36, 2, k4);" in body                           # the float4 views the pass declares at t36 / t37
    # the variant chosen at build (the measured policy / host hint / cache, or the test override) and its tables
    # built on demand (EnsureConvVariantBuffers) and aliased by SelectConvVariant
    assert f"FaldConvVariant(p.cols, p.rows, p.sub)" in c and f"SelectConvVariant({v}, " in c
    assert f"{v}->kTrueBuf = {v}->kTrueBufV[v]; {v}->kTrueSRV = {v}->kTrueSRVV[v]; {v}->kTrue4SRV = {v}->kTrue4SRVV[v];" in c
    d3d_h = (_ROOT / "shared" / "fald_d3d.h").read_text(encoding="utf-8")
    assert "FaldMakeConvVariantTables(" in c
    assert "FaldConvTableLayout(p.kTrue, p.sub, 2 * p.reachTrueC + 1, 2 * p.reachTrueR + 1, S)" in d3d_h
    assert "FaldConvTableLayout(p.kEst, p.sub, 2 * p.reachEstC + 1, 2 * p.reachEstR + 1, S)" in d3d_h


def test_boost_is_a_persistent_count_finished_by_the_decide_pass():
    """2026-10-22 (fald/core-speed): the boost's own 1-group pass went. The statistic pass adds (new flag - old flag) to
    the round's persistent counter per finished zone (an integer in any order: the map's non-black count after a full or
    a partial sweep); the decide pass (g_faldDecideSource) after each round's sweep walks the staircase by that count and
    writes the 2 x 1 result the conv reads. Both hosts bind the counters at u3 of the sweep and run the decide pass after
    it; the flag maps are cleared at build (the count starts at the map's zero)."""
    src = _SHADER.read_text(encoding="utf-8")
    stat, decide = _part(src, "g_faldStatSource"), _part(src, "g_faldDecideSource")
    assert "RWStructuredBuffer<uint> boostCount : register(u3);" in stat and "RWStructuredBuffer<uint> changeFlags : register(u5);" in stat
    assert "InterlockedAdd(boostCount[roundIdx], newA - oldA);" in stat
    assert stat.index("if (newA != oldA) {") < stat.index("InterlockedAdd(boostCount[roundIdx], newA - oldA);") < stat.index("activeOut[uint2(cx, cy)] = active ? 1.0f : 0.0f;")
    # the count runs only where a zone is finished: after the sliced pass's early return (zones of more than one slice
    # finish in the combine), under the LUT test
    assert stat.index("zonePart[ZonePartIndex(cx, cy, gid.z)] = q;") < stat.index("InterlockedAdd(boostCount[roundIdx], newA - oldA);")
    assert stat.index("if (boostN != 0u) {", stat.index("float stat = min(gMax[0]")) < stat.index("InterlockedAdd(boostCount[roundIdx], newA - oldA);")
    assert "RWTexture2D<float> boostOut : register(u4);" in decide and "uint count = boostCount[roundIdx];" in decide
    assert "[numthreads(1, 1, 1)]" in decide
    for path, v in ((_OVERLAY, "r"), (_HOOK, "m")):
        c = path.read_text(encoding="utf-8")
        assert "RunBoost(" not in c and "g_faldBoostSource" not in c
        assert f"{v}->boostCountUAV, nullptr," in c                                     # u3 of the sweep (u4 unused there)
        dev = "g_device" if v == "r" else "g_dev"
        assert f"FaldMakeCounterBuffer({dev}, 2, &{v}->boostCountBuf, &{v}->boostCountUAV)" in c   # zeroed at creation
        assert c.count("ClearUnorderedAccessViewFloat(" + v + "->activeUAV[") == 2         # the flag maps start zero
        assert f"RunDecide({v}, 0, partial);" in c and f"RunDecide({v}, 1, partial);" in c   # (the run's path sets the CB's runMode bit)
        assert c.index(f"RunStat({v}, 1);") < c.index(f"RunDecide({v}, 1, partial);") < c.index(f"RunConv({v}, mapSrv(trun.trueMap, 1")


# ---- zone sweeps in slices (work guide C14): the statistic pass and starfield S0 ---------------------------------------
_SWEEPS = {   # source: (partial written by the sliced pass, the combine's fold of it)
    # (2026-10-23: the record's spare lanes carry the always-on core's zone statistics — fald_core2.h: max mc, sum mc, sum ln —
    # when the core is on; 0 otherwise, so the record is the 2026-10-22 one bit for bit with the core off)
    "g_faldStatSource": ("q.f = float4(gMax[0], gSum[0], gPow[0], coreOn ? gCMax[0] : 0.0f);",
                         "q.u = uint4(gLit[0], gDim[0], coreOn ? asuint(gCSum[0]) : 0u, coreOn ? asuint(gCLn[0]) : 0u);",
                         "m = max(m, q.f.x); sum += q.f.y; powSum += q.f.z; lit += q.u.x; dim += q.u.y;",
                         "if (coreOn) { cMax = max(cMax, q.f.w); cSum += asfloat(q.u.z); cLn += asfloat(q.u.w); }"),
    "g_faldStarStatSource": ("q.f = float4(gMax[0], gSum[0], gMaxAll[0], gMin[0]);",
                             # (the fourth lane = the zone's sum of ln s, for every panel file since the blended background)
                             "q.u = uint4(gArg[0], gCount[0], asuint(gSumAll[0]), asuint(gLnS[0]));",
                             "mn = min(mn, q.f.w); sumAll += asfloat(q.u.z); count += q.u.y;", "lnS += asfloat(q.u.w);"),
}
# the sliced sweep's walk over a zone's pixels, the same text in every pass that sweeps zones (the two above and the fused
# star graph's S0F below): one thread = the same pixels in the same order, or the float sums differ in the last bits
_SWEEP_WALK = (
    "uint kEnd = min(n, (gid.z + 1u) * FALD_ZONE_SLICE_PX);",
    # (2026-10-22: k stepped with a carry on (lx, ly), 256 = sq * zw + sr, instead of a division and a modulo per pixel)
    "uint kS = gid.z * FALD_ZONE_SLICE_PX + tid.x, lx = kS % zw, ly = kS / zw, sq = 256u / zw, sr = 256u % zw;",
    "for (uint k = kS; k < kEnd; k += 256, ly += sq + ((lx + sr >= zw) ? 1u : 0u), lx = (lx + sr >= zw) ? lx + sr - zw : lx + sr) {",
    "uint px = originX + x0 + lx;", "uint py = originY + y0 + ly;",
)


def test_zone_slice_size_agrees_between_hlsl_cpp_and_the_emulator():
    from dlc.fald import gpuemu
    src = _SHADER.read_text(encoding="utf-8")
    common = _part(src, "g_faldCommonSource")
    n = int(re.search(r"static const uint FALD_ZONE_SLICE_PX = (\d+)u;", common).group(1))
    assert f"static const unsigned int FALD_ZONE_SLICE_PX = {n}u;" in src and gpuemu.ZONE_SLICE_PX == n
    assert n % 256 == 0, "a slice must be whole passes of the 256-thread group (the emulator's order assumes it)"
    assert "struct ZonePart { float4 f; uint4 u; };" in common and "static const unsigned int FALD_ZONE_PART_BYTES = 32u;" in src
    assert "uint ZoneSlices() { return (cellW * cellH + FALD_ZONE_SLICE_PX - 1u) / FALD_ZONE_SLICE_PX; }" in common
    assert "return (cellW * cellH + FALD_ZONE_SLICE_PX - 1u) / FALD_ZONE_SLICE_PX;" in src.split("inline unsigned int FaldZoneSlices")[1]


@pytest.mark.parametrize("name", sorted(_SWEEPS))
def test_zone_sweep_slices_and_its_combine_fold_the_same_record(name):
    body = _part(_SHADER.read_text(encoding="utf-8"), name)
    assert "RWStructuredBuffer<ZonePart> zonePart : register(u2);" in body
    # the sliced sweep: this group's slice only, the same thread stride as the one-group sweep before C14
    for line in _SWEEP_WALK:
        assert line in body, line
    # a zone of one slice finishes in its group as before; otherwise the group leaves its partial and stops
    guard = body.index("#ifndef FALD_ZONE_COMBINE")
    assert body.index("if (ZoneSlices() > 1u) {", guard) < body.index("zonePart[ZonePartIndex(cx, cy, gid.z)] = q;", guard)
    # the combine: every slice once, in order per thread, then the pass's own tree + finish; packed = unpacked
    assert "for (uint s = tid.x; s < ZoneSlices(); s += 256) {" in body
    assert "ZonePart q = zonePart[ZonePartIndex(cx, cy, s)];" in body
    for line in _SWEEPS[name]:
        assert line in body, line
    assert body.count("#ifdef FALD_ZONE_COMBINE") == 1 and body.count("#ifndef FALD_ZONE_COMBINE") == 1


# ---- the fused star graph (the rules above g_faldStarFuseSource): S0F = S0 + round 0's statistic in one sweep -------------
_REDUCE = re.compile(r"g\w+\[tid\.x\] (?:\+=|= (?:max|min)\()[^;]*;")          # one lane of the reduction tree


def _fused_variants(body: str) -> tuple[str, str]:
    """S0F's outputs: (the SLICE variant's block, every other variant's)."""
    m = re.match(r"\s*#ifdef FALD_STAR_FUSE_SLICE\n(.*?)#else\n(.*?)#endif\n", body, re.S)
    assert m, "S0F no longer starts with its two sets of outputs"
    return m.group(1), m.group(2)


def test_fused_star_sweep_walks_and_reduces_as_the_two_sweeps_it_replaces():
    """S0F must give S0's and the round-0 statistic's values BIT FOR BIT, so its pixel walk, its thread arrays and every lane
    of its reduction tree are theirs (the C++ tests "FALD star fuse: *" hold the pictures equal; this names the line)."""
    src = _SHADER.read_text(encoding="utf-8")
    body, stat, star = (_part(src, n) for n in ("g_faldStarFuseSource", "g_faldStatSource", "g_faldStarStatSource"))
    for line in _SWEEP_WALK:
        assert line in body, line
    arrays = re.compile(r"^groupshared (\w+) (\w+)\[256\];", re.M)
    both = set(arrays.findall(stat)) | set(arrays.findall(star))
    assert set(arrays.findall(body)) == both and len(arrays.findall(body)) == len(both) == 15     # 15 x 256 x 4 B of 32 KB
    tree = "for (uint stride = 128; stride > 0; stride >>= 1) {"
    for other in (stat, star):
        assert tree in other
        lanes = _REDUCE.findall(other[other.index(tree):])
        assert len(lanes) >= 5
        for lane in lanes:
            assert lane in body[body.index(tree):], lane
    # the brightest pixel's total order, and one PanelNits per pixel (+ the probe's own reads); nothing here balances or corrects
    for line in ("if (StarBetter(gMaxAll[tid.x], gArg[tid.x], gMaxAll[tid.x + stride], gArg[tid.x + stride], zw, zh)) {",
                 "return (uint)max(abs(2 * lx - ((int)zw - 1)) * (int)zh, abs(2 * ly - ((int)zh - 1)) * (int)zw);"):
        assert line in body and line in star, line
    code = re.sub(r"//[^\n]*", "", body)
    assert code.count("PanelNits(") == 2
    for absent in ("Balance(", "Correct(", "SampleFields(", "roundIdx"):
        assert absent not in code, absent


def test_fused_star_sweep_slices_fit_the_uav_slots_and_the_combine_folds_the_same_record():
    src = _SHADER.read_text(encoding="utf-8")
    body = _part(src, "g_faldStarFuseSource")
    assert 'inline const char* g_faldStarFuseSliceDefine = "#define FALD_STAR_FUSE_SLICE 1\\n";' in src
    assert 'inline const char* g_faldStarFuseCombineDefine = "#define FALD_STAR_FUSE_COMBINE 1\\n";' in src
    # the union of the two passes' outputs is 10 UAVs, D3D11 compute has 8: the slices' partials get a variant of their own
    uavs = re.compile(r"^RW\w+<[^>]+> (\w+) : register\(u(\d)\);", re.M)
    sliced, finish = (dict(uavs.findall(b)) for b in _fused_variants(body))
    assert sliced == {"starPartOut": "2", "coreNodePart": "7"}
    assert finish == {"starStatOut": "0", "starBgOut": "1", "driveOut": "2", "boostCount": "3", "coreStatOut": "4",
                      "changeFlags": "5", "coreNodePeakOut": "6", "activeOut": "7"}
    assert len(uavs.findall(body)) == len(sliced) + len(finish)
    assert "StructuredBuffer<ZonePart> starPartIn : register(t21);" in body and "StructuredBuffer<uint> coreNodePartIn : register(t22);" in body
    # two records per slice: [2 i] = S0's, its ln sum included; [2 i + 1] = the statistic pass's other sums
    out = body[body.index("#ifdef FALD_STAR_FUSE_SLICE", body.index("[numthreads(")):]
    packed = ("const uint at = 2u * ZonePartIndex(cx, cy, gid.z);",
              "q.f = float4(gMax[0], gSum[0], gMaxAll[0], gMin[0]);",
              "q.u = uint4(gArg[0], gCount[0], asuint(gSumAll[0]), asuint(gLnS[0]));",
              "starPartOut[at] = q;",
              "q.f = float4(gPow[0], coreOn ? gCMax[0] : 0.0f, coreOn ? gCSum[0] : 0.0f, coreOn ? gCLn[0] : 0.0f);",
              "q.u = uint4(gLit[0], gDim[0], 0u, 0u);",
              "starPartOut[at + 1u] = q;")
    at = [out.index(line) for line in packed]
    assert at == sorted(at)
    fold = body[body.index("#ifdef FALD_STAR_FUSE_COMBINE", body.index("[numthreads(")):]
    unpacked = ("for (uint s = tid.x; s < ZoneSlices(); s += 256) {",
                "const uint at = 2u * ZonePartIndex(cx, cy, s);",
                "ZonePart q = starPartIn[at], r = starPartIn[at + 1u];",
                "m = max(m, q.f.x); sum += q.f.y;",
                "if (StarBetter(mAll, kAll, q.f.z, q.u.x, zw, zh)) { mAll = q.f.z; kAll = q.u.x; }",
                "mn = min(mn, q.f.w); sumAll += asfloat(q.u.z); count += q.u.y;",
                "lnS += asfloat(q.u.w);",
                "powSum += r.f.x; lit += r.u.x; dim += r.u.y;",
                "if (coreOn) { cMax = max(cMax, r.f.y); cSum += r.f.z; cLn += r.f.w; }")
    at = [fold.index(line) for line in unpacked]
    assert at == sorted(at) and at[-1] < fold.index("#else")
    # the node partials keep the statistic pass's layout, written by the slices and read by the fold
    assert "coreNodePart[ZonePartIndex(cx, cy, gid.z) * sub * sub + tid.x] = gNodeMax[tid.x];" in out
    assert "v = max(v, coreNodePartIn[ZonePartIndex(cx, cy, s2) * sub * sub + tid.x]);" in fold
    assert "inline unsigned int FaldStarPartRecords(unsigned int zones, unsigned int slices) { return zones * slices * 2u; }" in src


def test_fused_star_sweep_leaves_a_touched_speck_zone_to_the_list():
    """S0F on the touched-zone list keeps a speck zone's (gate > 0) previous round-0 values and stamps it pending; S3 lists the pending
    zones and those whose plan moved where Balance acts. The stamp's place and the boost count's + (new - old) are what the
    two passes and the hosts' buffer must agree on."""
    src = _SHADER.read_text(encoding="utf-8")
    body, s3 = _part(src, "g_faldStarFuseSource"), _part(src, "g_faldStarListSource")
    assert "const bool pending = (gate > 0.0f) && (RunModePartial() == 1u);" in body
    assert "changeFlags[4u + cy * cols + cx] = (starRunSeq << 3) | 1u;" in body and "InterlockedOr(changeFlags[2], 4u);" in body
    assert "uint s = changeFlags[4u + (uint)y * cols + (uint)x];" in s3
    assert "const bool hasGate = starPlan2Tex.Load(int3(id.xy, 0)).z > 0.0f;" in s3
    assert "if (changeFlags[3] == 0u) list = hasGate && (own != 0u || changed);" in s3
    assert "constexpr unsigned int FALD_CHANGE_FLAGS = 4;" in (_ROOT / "shared" / "fald_change.h").read_text(encoding="utf-8")
    add, flag = body.index("InterlockedAdd(boostCount[0], newA - oldA);"), body.index("activeOut[uint2(cx, cy)] = active ? 1.0f : 0.0f;")
    assert body.index("if (pending) {") < body.index("if (newA != oldA) {") < add < flag
    # the gate: [z] the threshold, [zones] "some zone acts", [zones + 1 + z] act
    assert "inline unsigned int FaldStarGateWords(unsigned int zones) { return 2u * zones + 1u; }" in src
    assert "static const float STAR_GATE_EPS = 1.0f / 1024.0f;" in s3
    assert "const bool can = hasGate && W > 0.0f && !(Q >= starNbHi + STAR_GATE_EPS);" in s3
    assert "starGateOut[z] = can ? asuint(exp(L - STAR_GATE_EPS)) : 0x7F7FFFFFu;" in s3
    assert "starGateOut[Z + 1u + z] = act;" in s3 and "if (act != 0u) InterlockedOr(starGateOut[Z], 1u);" in s3


def test_s0_and_the_fused_sweep_hold_the_zone_rule_word_for_word():
    """The star rule of a zone (background, probe, sparse, gate) is written out in S0 and in S0F: one changed alone would make
    the picture depend on which graph runs."""
    src = _SHADER.read_text(encoding="utf-8")
    blocks = []
    for name in ("g_faldStarStatSource", "g_faldStarFuseSource"):
        body = re.sub(r"//[^\n]*", "", _part(src, name))
        first, last = "const float peak = gMax[0], total = gSum[0];", "const float gate = saturate(FALD_STAR_GATE_INV * sparse);"
        assert body.count(first) == body.count(last) == 1, name
        blocks.append([ln.strip() for ln in body[body.index(first):body.index(last) + len(last)].splitlines() if ln.strip()])
    assert blocks[0] == blocks[1] and len(blocks[0]) > 40
    # the probe's four runs fit the 256 groupshared slots, 64 a direction, whatever the span (shared/fald_starfield.h: <= 31)
    assert "const uint pN = min(2u * starSpan, 64u);" in blocks[0] and "if (tid.x < 4u * pN) {" in blocks[0]


@pytest.mark.parametrize("path, v", [(_OVERLAY, "r"), (_HOOK, "m")], ids=["overlay", "hook"])
def test_both_paths_give_the_probe_the_frame_and_the_partial_path_its_reach(path, v):
    """The cross-run probe reads the frame (t0) up to 2 starSpan px beyond the zone, in whichever pass FINISHES the zone: the
    combine passes need t0 too, and the partial path must sweep the zones that far around a changed rectangle."""
    c = re.sub(r"//[^\n]*", "", path.read_text(encoding="utf-8"))
    for fn, combine in (("RunStarS0", r"StarStatCombineCS|g_starStatCombineCS"), ("RunStarFuse", r"StarFuseCombineCS|g_starFuseCombineCS")):
        body = re.search(r"static void " + fn + r"\([^;{]*\) \{.*?\n\}", c, re.S).group(0)
        bind = body.index("CSSetShaderResources(0, 2, in2)")
        fold = re.search(r"CSSetShader\(\w*(?:" + combine + ")", body).start()
        assert bind < fold and "CSSetShaderResources(0," not in body[bind + 10:], fn   # bound once, for both dispatches
        assert "UnbindCompute" not in body[bind:fold], fn
    change_h = (_ROOT / "shared" / "fald_change.h").read_text(encoding="utf-8")
    assert "unsigned int inflatePx = 0u" in change_h
    assert re.search(r"const unsigned int inflatePx = [^;]*\? 2u \* FaldStarSpan\([^;]*[aA]reaHi\) : 0u;", c)
    assert re.search(r"FaldTouchedZones\([^;]*, inflatePx\)", c)


@pytest.mark.parametrize("path, v", [(_OVERLAY, "r"), (_HOOK, "m")], ids=["overlay", "hook"])
def test_both_paths_run_the_fused_star_graph_or_none_of_it(path, v):
    c = path.read_text(encoding="utf-8")
    dev = "g_device" if v == "r" else "g_dev"
    shader_set = (_ROOT / "shared" / "fald_shader_set.h").read_text(encoding="utf-8")
    for sid, text, name in (("FALD_SH_STAR_FUSE", "common + g_faldStarFuseSource", "FaldStarFuseCS"),
                            ("FALD_SH_STAR_FUSE_SLICE", "std::string(g_faldStarFuseSliceDefine) + common + g_faldStarFuseSource", "FaldStarFuseSliceCS"),
                            ("FALD_SH_STAR_FUSE_COMBINE", "std::string(g_faldStarFuseCombineDefine) + common + g_faldStarFuseSource",
                             "FaldStarFuseCombineCS"),
                            ("FALD_SH_STAR_LIST", "common + g_faldStarListSource", "FaldStarListCS")):
        assert f"case {sid}: return {text};" in shader_set
        assert f'"{name}"' in shader_set
        assert re.search(sid + r"\b", c), f"{sid} is not created from the shipped bytecode"
    # the buffers: one stamp per zone behind the change flags; the gate, the list, two records per slice
    assert f"FaldMakeCounterBuffer({dev}, FALD_CHANGE_FLAGS + p.cols * p.rows, &{v}->changeFlagsBuf, &{v}->changeFlagsUAV)" in c
    assert f"FaldMakeTypedUintBuffer({dev}, FaldStarGateWords(zones), &{v}->starGateBuf, &{v}->starGateUAV, &{v}->starGateSRV)" in c
    assert f"FaldMakeTypedUintBuffer({dev}, zones, &{v}->starListBuf, &{v}->starListUAV, &{v}->starListSRV)" in c
    assert f"FaldMakeZonePartBufferSRV({dev}, FaldStarPartRecords(zones, {v}->zoneSlices)," in c
    # S0F is dispatched like S0: the full lattice, the touched zones, or either by the decide pass's arguments
    s0, fused = (re.search(r"static void " + n + r"\([^;{]*\) \{.*?\n\}", c, re.S).group(0) for n in ("RunStarS0", "RunStarFuse"))
    calls = re.compile(r"Dispatch(?:Indirect)?\([^;]*\);")
    assert calls.findall(fused) == calls.findall(s0) and len(calls.findall(s0)) == 8
    assert "CSSetSamplers(0, 1," in fused, "RunStarFuse calls DriveOf and must bind the linear/clamp sampler at s0"
    # ... and above the zone limit (the list's indirect group count) the hosts run the separate sweeps
    assert "static const unsigned int FALD_STAR_FUSE_ZONES_MAX = 65535u;" in _SHADER.read_text(encoding="utf-8")
    assert "FALD_STAR_FUSE_ZONES_MAX" in re.sub(r"//[^\n]*", "", c)
    assert "g_faldStarFuseOverride" in re.sub(r"//[^\n]*", "", c)


@pytest.mark.parametrize("path, v", [(_OVERLAY, "r"), (_HOOK, "m")], ids=["overlay", "hook"])
def test_both_paths_dispatch_the_slices_and_run_the_combine(path, v):
    c = path.read_text(encoding="utf-8")
    assert f"{v}->zoneSlices = FaldZoneSlices(p.cellW, p.cellH);" in c
    assert c.count(f"Dispatch(p.cols, p.rows, {v}->zoneSlices);") == 3                 # stat, S0, the fused S0F
    assert c.count(f"if ({v}->zoneSlices > 1) {{") == 3
    # the overlay compiles from a source set (FaldShaderSources: shared/fald_shader.h by default, a frozen copy in the
    # bit-identity test, docs/fald-fractional-pitch.md) when it does not take the shipped bytecode; the hook creates its
    # shaders from the shipped bytecode alone (2026-11-12: nothing is compiled inside dwm.exe) — the bytecode of the ONE
    # list shared/fald_shader_set.h, whose text for the two combine variants is the define + the same sources (the C++
    # test "FALD: the shipped shader bytecode is D3DCompile of the current source" holds the blobs to that text)
    shader_set = (_ROOT / "shared" / "fald_shader_set.h").read_text(encoding="utf-8")
    assert "const std::string combine = std::string(g_faldZoneCombineDefine) + common;" in shader_set
    for src, alias, combine, sid, hook_var in (("g_faldStatSource", "stat", "StatCombineCS", "FALD_SH_STAT_COMBINE", "g_statCombineCS"),
                                               ("g_faldStarStatSource", "starStat", "StarStatCombineCS", "FALD_SH_STAR_STAT_COMBINE",
                                                "g_starStatCombineCS")):
        assert f"case {sid}: return combine + {src};" in shader_set, f"{sid} is not the combine variant of {src}"
        assert f'"Fald{combine}"' in shader_set
        if v == "r":
            assert c.count("g_faldZoneCombineDefine") >= 1
            assert re.search(r"src\." + alias + r',\s*"Fald' + combine + '"', c), f"{combine} not compiled from src.{alias}"
            assert f"s.{alias} = {src};" in c, f"FaldDefaultShaderSources does not map {alias} to {src}"
            assert sid in c, f"{sid} is not created from the shipped bytecode"
        else:
            assert re.search(r"case " + sid + r":[^\n]*&" + hook_var + r"\)", c), f"{combine} not created from {sid}'s bytecode"
    assert f"FaldSafeRelease({v}->zonePartUAV); FaldSafeRelease({v}->zonePartBuf);" in c
    assert f"if ({v}->zoneSlices > FALD_ZONE_SLICES_MAX)" in c                            # a slice grid D3D11 cannot dispatch
    assert "static const unsigned int FALD_ZONE_SLICES_MAX = 65535u;" in _SHADER.read_text(encoding="utf-8")

