// FALD panel-parameter loader + lattice check (src/fald.cpp). The file layout is the DLC exporter's
// (DLC/src/dlc/fald/export.py docstring): 32-word header (FLD1), 40-word (FLD2, + pedestal colour) or
// 48-word (FLD3, + signal transfer words 40/41 for SDR/ACM gamma fits) or 104-word (FLD4, + the black-frame LED boost
// block, words 48-103; FLD5 = FLD4 + the P10 zone statistic, words 42-46), curve[curve_n], k_true, k_est. No D3D here
// (but the P10 ctxpow WARP case and the opt-in WARP cases at the end) —
// the GPU passes are checked against the Python reference by DLC's fald_compare_dump on a live dump.
#include "doctest.h"
#include <cstring>
#include <utility>
#include "../src/fald.h"
#include "../src/types.h"
#include "../src/globals.h"
#include "../src/actions/actions.h"
#include "../shared/fald_core_governor.h"   // g_faldCoreHoldOverride (the temporal WARP case)
#include "../shared/fald_shader.h"          // FaldZoneSlices (the P10 ctxpow WARP case)
#include <d3dcompiler.h>
#include <DirectXPackedVector.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace {

struct FaldTempFile {
    std::wstring path;
    explicit FaldTempFile(const wchar_t* name) : path(name) {}
    ~FaldTempFile() { _wremove(path.c_str()); }
};

// A minimal but complete FLD1 image: 2x2 cells of 80x45 px, sub 2, reach 1 in every direction,
// a 16-entry curve. Header words 26..30 (fades / smoothing) are zero unless the caller sets them.
struct Image {
    std::vector<uint32_t> header = std::vector<uint32_t>(32, 0);
    std::vector<float> curve, kTrue, kEst;

    static Image Valid() {
        Image im;
        auto U = [&](int i, uint32_t v) { im.header[i] = v; };
        auto F = [&](int i, float v) { std::memcpy(&im.header[i], &v, 4); };
        U(0, 0x464C4431u);                       // 'FLD1'
        U(1, 2); U(2, 2); U(3, 2);               // cols, rows, sub
        U(4, 80); U(5, 45); U(6, 0); U(7, 0);    // cell w/h, origin
        U(8, 1); U(9, 1); U(10, 1); U(11, 1);    // reach true c/r, est c/r
        U(12, 16);                               // curve_n
        F(13, 1842.0f); F(14, 0.001f); F(15, 1150.0f);
        F(16, 0.2f); F(17, 0.7f); F(18, 0.1f);
        F(19, 0.25f); F(20, 4.0f); F(21, 0.5f);
        F(22, -4.6f); F(23, 9.2f); F(24, -16.1f); F(25, -24.4f);
        for (int i = 0; i < 16; i++) im.curve.push_back(i / 15.0f);
        const size_t n = 2 * 2 * 3 * 3;
        for (size_t i = 0; i < n; i++) { im.kTrue.push_back(0.01f * (float)i); im.kEst.push_back(0.02f * (float)i); }
        return im;
    }
    void SetF(int word, float v) { std::memcpy(&header[word], &v, 4); }
    std::vector<char> Bytes() const {
        std::vector<char> b;
        auto put = [&](const void* p, size_t n) { b.insert(b.end(), (const char*)p, (const char*)p + n); };
        put(header.data(), header.size() * 4);
        put(curve.data(), curve.size() * 4);
        put(kTrue.data(), kTrue.size() * 4);
        put(kEst.data(), kEst.size() * 4);
        return b;
    }
};

void WriteBytes(const std::wstring& path, const std::vector<char>& b) {
    std::ofstream f(path, std::ios::binary);
    f.write(b.data(), (std::streamsize)b.size());
}

}  // namespace

TEST_CASE("FALD loader: a valid file round-trips its header and tables") {
    FaldTempFile tf(L"test_fald_valid.bin");
    Image im = Image::Valid();
    WriteBytes(tf.path, im.Bytes());
    FaldPanelParams p; std::string err;
    REQUIRE(LoadFaldPanelParams(tf.path, p, err));
    CHECK(err.empty());
    CHECK(p.cols == 2); CHECK(p.rows == 2); CHECK(p.sub == 2);
    CHECK(p.cellW == 80); CHECK(p.cellH == 45);
    CHECK(p.reachTrueC == 1); CHECK(p.reachEstR == 1);
    CHECK(p.curveN == 16);
    CHECK(p.white == doctest::Approx(1842.0f));
    CHECK(p.area0 == doctest::Approx(1150.0f));
    CHECK(p.w[1] == doctest::Approx(0.7f));
    CHECK(p.gainMin == doctest::Approx(0.25f)); CHECK(p.gainMax == doctest::Approx(4.0f));
    CHECK(p.driveFloor == doctest::Approx(0.5f));
    CHECK(p.estPhasePx == doctest::Approx(-16.1f));
    CHECK(p.curve.size() == 16); CHECK(p.kTrue.size() == 36); CHECK(p.kEst.size() == 36);
    CHECK(p.curve[15] == doctest::Approx(1.0f));
    CHECK(p.kEst[5] == doctest::Approx(0.10f));
    // words 26..30 zero -> loader defaults (older files)
    CHECK(p.fadeLo == doctest::Approx(0.004f)); CHECK(p.fadeHi == doctest::Approx(0.03f));
    CHECK(p.gainSmoothCells == doctest::Approx(0.35f));
    CHECK(p.lumFadeLo == doctest::Approx(0.5f)); CHECK(p.lumFadeHi == doctest::Approx(5.0f));
}

TEST_CASE("FALD loader: optional header words override the defaults") {
    FaldTempFile tf(L"test_fald_words.bin");
    Image im = Image::Valid();
    im.SetF(26, 0.002f); im.SetF(27, 0.05f);   // deep-dark fade
    im.SetF(28, 0.5f);                          // gain low-pass sigma (cells)
    im.SetF(29, 1.0f); im.SetF(30, 8.0f);       // pixel-luminance fade (nits)
    WriteBytes(tf.path, im.Bytes());
    FaldPanelParams p; std::string err;
    REQUIRE(LoadFaldPanelParams(tf.path, p, err));
    CHECK(p.fadeLo == doctest::Approx(0.002f)); CHECK(p.fadeHi == doctest::Approx(0.05f));
    CHECK(p.gainSmoothCells == doctest::Approx(0.5f));
    CHECK(p.lumFadeLo == doctest::Approx(1.0f)); CHECK(p.lumFadeHi == doctest::Approx(8.0f));
}

TEST_CASE("FALD loader: implausible lum-fade words are refused, not defaulted") {
    FaldTempFile tf(L"test_fald_lumfade_bad.bin");
    Image im = Image::Valid();
    im.SetF(29, 8.0f); im.SetF(30, 1.0f);       // lo > hi
    WriteBytes(tf.path, im.Bytes());
    FaldPanelParams p; std::string err;
    CHECK_FALSE(LoadFaldPanelParams(tf.path, p, err));
    CHECK(err.find("lum_fade") != std::string::npos);
}

TEST_CASE("FALD loader: bad magic, truncation and size mismatch are refused") {
    FaldPanelParams p; std::string err;
    {
        FaldTempFile tf(L"test_fald_magic.bin");
        Image im = Image::Valid();
        im.header[0] = 0x31444C46u;   // 'FLD1' byte-swapped
        WriteBytes(tf.path, im.Bytes());
        CHECK_FALSE(LoadFaldPanelParams(tf.path, p, err));
        CHECK(err.find("magic") != std::string::npos);
    }
    {
        FaldTempFile tf(L"test_fald_short.bin");
        std::vector<char> b = Image::Valid().Bytes();
        b.resize(100);
        WriteBytes(tf.path, b);
        CHECK_FALSE(LoadFaldPanelParams(tf.path, p, err));
        CHECK(err.find("short") != std::string::npos);
    }
    {
        FaldTempFile tf(L"test_fald_size.bin");
        Image im = Image::Valid();
        im.kEst.pop_back();   // one float short of the declared tables
        WriteBytes(tf.path, im.Bytes());
        CHECK_FALSE(LoadFaldPanelParams(tf.path, p, err));
        CHECK(err.find("size mismatch") != std::string::npos);
    }
    {
        FaldTempFile tf(L"test_fald_header.bin");
        Image im = Image::Valid();
        im.SetF(13, 0.0f);   // white must be > 0
        WriteBytes(tf.path, im.Bytes());
        CHECK_FALSE(LoadFaldPanelParams(tf.path, p, err));
        CHECK(err.find("implausible header") != std::string::npos);
    }
    CHECK_FALSE(LoadFaldPanelParams(L"test_fald_does_not_exist.bin", p, err));
    CHECK(err.find("open") != std::string::npos);
}

TEST_CASE("FALD lattice must lie inside the monitor frame") {
    FaldPanelParams p;
    p.cols = 48; p.rows = 48; p.cellW = 80; p.cellH = 45; p.originX = 0; p.originY = 0;
    p.latW = 3840; p.latH = 2160;                 // the loader's extent of a whole-pixel lattice (cols * cellW x rows * cellH)
    CHECK(FaldLatticeFits(p, 3840, 2160));        // the PA32UCXR grid on its own frame
    CHECK_FALSE(FaldLatticeFits(p, 2560, 1440));  // a smaller mode: refuse, never wrap
    CHECK_FALSE(FaldLatticeFits(p, 3840, 2159));
    p.originX = 1;
    CHECK_FALSE(FaldLatticeFits(p, 3840, 2160));  // origin pushes the last column off-screen
    p.originX = 0; p.cols = 24; p.latW = 1920;
    CHECK(FaldLatticeFits(p, 3840, 2160));        // a lattice smaller than the frame is fine
    CHECK_FALSE(FaldLatticeFits(p, 0, 2160));
    p.latW = 0;                                   // never produced by the loader: no extent, no lattice
    CHECK_FALSE(FaldLatticeFits(p, 3840, 2160));
}

TEST_CASE("FALD loader: an FLD1 file has a white pedestal; FLD2 carries the pedestal colour") {
    FaldTempFile tf(L"test_fald_fld1_ped.bin");
    WriteBytes(tf.path, Image::Valid().Bytes());
    FaldPanelParams p; std::string err;
    REQUIRE(LoadFaldPanelParams(tf.path, p, err));
    CHECK_FALSE(p.hasPedColour);
    CHECK(p.pedRGB[0] == doctest::Approx(1.0f)); CHECK(p.pedRGB[1] == doctest::Approx(1.0f)); CHECK(p.pedRGB[2] == doctest::Approx(1.0f));
    CHECK(p.pedModeFile == 0u);

    // FLD2: the same 32 words + 8 (m_r m_g m_b, mode, 4 reserved); tables follow at byte 160
    FaldTempFile tf2(L"test_fald_fld2_ped.bin");
    Image im = Image::Valid();
    im.header[0] = 0x464C4432u;                                  // 'FLD2'
    im.header.resize(40, 0);
    // weights 0.2/0.7/0.1: sum(w * m) = 0.2*0.756 + 0.7*1.057 + 0.1*1.366 = 1.0277 (within the 0.9..1.1 gate)
    im.SetF(32, 0.756f); im.SetF(33, 1.057f); im.SetF(34, 1.366f); im.header[35] = 1u;
    WriteBytes(tf2.path, im.Bytes());
    FaldPanelParams q;
    REQUIRE(LoadFaldPanelParams(tf2.path, q, err));
    CHECK(q.hasPedColour);
    CHECK(q.pedRGB[0] == doctest::Approx(0.756f)); CHECK(q.pedRGB[2] == doctest::Approx(1.366f));
    CHECK(q.pedModeFile == 1u);
    CHECK(q.curve.size() == 16); CHECK(q.kEst[5] == doctest::Approx(0.10f));   // tables read from the 160-byte offset
    CHECK(q.tmin == doctest::Approx(0.001f));
}

TEST_CASE("FALD loader: implausible pedestal colour words are refused") {
    FaldPanelParams p; std::string err;
    {
        FaldTempFile tf(L"test_fald_fld2_neg.bin");
        Image im = Image::Valid(); im.header[0] = 0x464C4432u; im.header.resize(40, 0);
        im.SetF(32, -0.1f); im.SetF(33, 1.2f); im.SetF(34, 1.3f);   // a negative channel
        WriteBytes(tf.path, im.Bytes());
        CHECK_FALSE(LoadFaldPanelParams(tf.path, p, err));
        CHECK(err.find("pedestal") != std::string::npos);
    }
    {
        FaldTempFile tf(L"test_fald_fld2_lum.bin");
        Image im = Image::Valid(); im.header[0] = 0x464C4432u; im.header.resize(40, 0);
        im.SetF(32, 2.0f); im.SetF(33, 2.0f); im.SetF(34, 2.0f);      // luminance share 2.0: not normalised
        WriteBytes(tf.path, im.Bytes());
        CHECK_FALSE(LoadFaldPanelParams(tf.path, p, err));
        CHECK(err.find("pedestal") != std::string::npos);
    }
    {
        FaldTempFile tf(L"test_fald_fld2_mode.bin");
        Image im = Image::Valid(); im.header[0] = 0x464C4432u; im.header.resize(40, 0);
        im.SetF(32, 1.0f); im.SetF(33, 1.0f); im.SetF(34, 1.0f); im.header[35] = 7u;   // unknown mode
        WriteBytes(tf.path, im.Bytes());
        CHECK_FALSE(LoadFaldPanelParams(tf.path, p, err));
        CHECK(err.find("pedestal") != std::string::npos);
    }
    {
        FaldTempFile tf(L"test_fald_fld2_short.bin");
        Image im = Image::Valid(); im.header[0] = 0x464C4432u;         // FLD2 magic on a 32-word file: words 32-34 are
        WriteBytes(tf.path, im.Bytes());                                // curve samples -> implausible colour (or size mismatch)
        CHECK_FALSE(LoadFaldPanelParams(tf.path, p, err));
        CHECK((err.find("pedestal") != std::string::npos || err.find("size mismatch") != std::string::npos));
    }
}

TEST_CASE("FALD panel file pedestal-colour peek") {
    FaldTempFile tf(L"test_fald_peek1.bin");
    WriteBytes(tf.path, Image::Valid().Bytes());
    CHECK_FALSE(FaldPanelFileHasPedColour(tf.path));
    FaldTempFile tf2(L"test_fald_peek2.bin");
    Image im = Image::Valid(); im.header[0] = 0x464C4432u; im.header.resize(40, 0);
    im.SetF(32, 1.0f); im.SetF(33, 1.0f); im.SetF(34, 1.0f);
    WriteBytes(tf2.path, im.Bytes());
    CHECK(FaldPanelFileHasPedColour(tf2.path));
    CHECK_FALSE(FaldPanelFileHasPedColour(L"test_fald_peek_missing.bin"));
}

TEST_CASE("FALD loader: FLD2 colour-part gain and fade words") {
    FaldPanelParams p; std::string err;
    {
        FaldTempFile tf(L"test_fald_chroma_default.bin");
        Image im = Image::Valid(); im.header[0] = 0x464C4432u; im.header.resize(40, 0);
        im.SetF(32, 1.0f); im.SetF(33, 1.0f); im.SetF(34, 1.0f);                 // word 36 == 0: defaults
        WriteBytes(tf.path, im.Bytes());
        REQUIRE(LoadFaldPanelParams(tf.path, p, err));
        CHECK(p.chromaGain == doctest::Approx(1.0f)); CHECK(p.chromaLo < 0.0f); CHECK(p.chromaHi < 0.0f);
    }
    {
        FaldTempFile tf(L"test_fald_chroma_nofade.bin");
        Image im = Image::Valid(); im.header[0] = 0x464C4432u; im.header.resize(40, 0);
        im.SetF(32, 1.0f); im.SetF(33, 1.0f); im.SetF(34, 1.0f); im.SetF(36, 3.0f);   // gain 3, no fade
        WriteBytes(tf.path, im.Bytes());
        REQUIRE(LoadFaldPanelParams(tf.path, p, err));
        CHECK(p.chromaGain == doctest::Approx(3.0f)); CHECK(p.chromaLo == doctest::Approx(0.0f)); CHECK(p.chromaHi == doctest::Approx(0.0f));
    }
    {
        FaldTempFile tf(L"test_fald_chroma_fade.bin");
        Image im = Image::Valid(); im.header[0] = 0x464C4432u; im.header.resize(40, 0);
        im.SetF(32, 1.0f); im.SetF(33, 1.0f); im.SetF(34, 1.0f); im.SetF(36, 2.0f); im.SetF(37, 0.2f); im.SetF(38, 1.0f);
        WriteBytes(tf.path, im.Bytes());
        REQUIRE(LoadFaldPanelParams(tf.path, p, err));
        CHECK(p.chromaLo == doctest::Approx(0.2f)); CHECK(p.chromaHi == doctest::Approx(1.0f));
    }
    {
        FaldTempFile tf(L"test_fald_chroma_bad.bin");
        Image im = Image::Valid(); im.header[0] = 0x464C4432u; im.header.resize(40, 0);
        im.SetF(32, 1.0f); im.SetF(33, 1.0f); im.SetF(34, 1.0f); im.SetF(36, 2.0f); im.SetF(37, 1.0f); im.SetF(38, 0.2f);   // lo > hi
        WriteBytes(tf.path, im.Bytes());
        CHECK_FALSE(LoadFaldPanelParams(tf.path, p, err));
        CHECK(err.find("chroma") != std::string::npos);
    }
}

// The conv pass's kernel-table layout (shared/fald_panel.h FaldConvTableLayout; the shader reads tap (jj, ii) of
// sub-offset so = g * S + s at float (g * Ht + jj) * FaldConvRowStride(Wt, S) + ii * S + s, four at a time).
TEST_CASE("FALD conv table layout: every weight lands where the pass reads it, rows padded to float4s, spare slices zero") {
    for (unsigned int sub : { 1u, 2u, 3u, 8u })
        for (unsigned int Wt : { 1u, 3u, 13u, 35u })
            for (unsigned int Ht : { 1u, 5u, 59u })
                for (unsigned int S : { 1u, 2u, 4u, 8u }) {
                    std::vector<float> k((size_t)sub * sub * Ht * Wt);
                    for (size_t i = 0; i < k.size(); i++) k[i] = (float)(i + 1) * 0.5f;
                    const std::vector<float> out = FaldConvTableLayout(k, sub, Wt, Ht, S);
                    const unsigned int stride = FaldConvRowStride(Wt, S), groups = FaldConvGroups(sub, S);
                    REQUIRE(stride % 4 == 0);
                    REQUIRE(stride >= Wt * S);
                    REQUIRE(groups * S >= sub * sub);
                    REQUIRE(out.size() == (size_t)groups * Ht * stride);
                    REQUIRE(out.size() % 4 == 0);
                    double sum = 0.0;
                    for (unsigned int so = 0; so < sub * sub; so++)
                        for (unsigned int jj = 0; jj < Ht; jj++)
                            for (unsigned int ii = 0; ii < Wt; ii++) {
                                const float want = k[((size_t)so * Ht + jj) * Wt + ii];
                                const float got = out[((size_t)(so / S) * Ht + jj) * stride + 4 + (size_t)ii * S + so % S];
                                CHECK(got == want);
                                sum += want;
                            }
                    double outSum = 0.0;
                    for (unsigned int g = 0; g < groups; g++)
                        for (unsigned int jj = 0; jj < Ht; jj++) {
                            const float* row = &out[((size_t)g * Ht + jj) * stride];
                            int lo = 0, hi = 0;
                            std::memcpy(&lo, &row[0], 4); std::memcpy(&hi, &row[1], 4);
                            CHECK(lo == 0); CHECK(hi == (int)Wt - 1);                   // every tap non-zero: full rows
                            CHECK(row[2] == 0.0f); CHECK(row[3] == 0.0f);
                            for (unsigned int e = 4; e < stride; e++) outSum += row[e];
                        }
                    CHECK(outSum == doctest::Approx(sum).epsilon(1e-9));   // the padding and the spare slices hold nothing else
                }
    CHECK(FaldConvRowStride(35, 1) == 40);
    CHECK(FaldConvRowStride(35, 2) == 76);
    CHECK(FaldConvRowStride(13, 8) == 108);
    // the per-row ranges: an estimate table with a hard support (zeros outside), its rows' non-zero spans; a table with a
    // negative tap keeps full rows (the sign of a zero sum could change); an all-zero row is an empty range
    {
        const unsigned int Wt = 7, Ht = 3, sub = 2;                       // 4 slices
        std::vector<float> k((size_t)sub * sub * Ht * Wt, 0.0f);
        auto at = [&](unsigned int so, unsigned int jj, unsigned int ii) -> float& { return k[((size_t)so * Ht + jj) * Wt + ii]; };
        at(0, 0, 2) = 1.0f; at(0, 0, 4) = 1.0f;                            // slice 0 row 0: taps 2..4
        at(1, 0, 5) = 2.0f;                                               // slice 1 row 0: tap 5
        at(2, 1, 0) = 3.0f; at(3, 1, 6) = 3.0f;                            // slices 2 / 3 row 1: taps 0 and 6
        for (unsigned int S : { 1u, 2u, 4u }) {
            const std::vector<float> out = FaldConvTableLayout(k, sub, Wt, Ht, S);
            const unsigned int stride = FaldConvRowStride(Wt, S);
            auto range = [&](unsigned int g, unsigned int jj) {
                int lo = 0, hi = 0;
                std::memcpy(&lo, &out[((size_t)g * Ht + jj) * stride], 4); std::memcpy(&hi, &out[((size_t)g * Ht + jj) * stride + 1], 4);
                return std::make_pair(lo, hi);
            };
            if (S == 1) {
                CHECK(range(0, 0) == std::make_pair(2, 4)); CHECK(range(1, 0) == std::make_pair(5, 5));
                CHECK(range(2, 1) == std::make_pair(0, 0)); CHECK(range(3, 1) == std::make_pair(6, 6));
                CHECK(range(0, 2) == std::make_pair(1, 0));                 // all zero: empty
            } else if (S == 2) {
                CHECK(range(0, 0) == std::make_pair(2, 5)); CHECK(range(1, 1) == std::make_pair(0, 6));
                CHECK(range(1, 0) == std::make_pair(1, 0));
            } else {
                CHECK(range(0, 0) == std::make_pair(2, 5)); CHECK(range(0, 1) == std::make_pair(0, 6)); CHECK(range(0, 2) == std::make_pair(1, 0));
            }
        }
        at(0, 2, 3) = -0.0f;                                              // a -0 tap anywhere: full rows throughout
        const std::vector<float> full = FaldConvTableLayout(k, sub, Wt, Ht, 2);
        int lo = 0, hi = 0;
        std::memcpy(&lo, &full[0], 4); std::memcpy(&hi, &full[1], 4);
        CHECK(lo == 0); CHECK(hi == (int)Wt - 1);
    }
    CHECK(FaldConvGroups(8, 8) == 8);
    CHECK(FaldConvGroups(3, 8) == 2);
    CHECK(FaldConvGroups(1, 8) == 1);
}

TEST_CASE("FALD constant buffer is 88 words") {
    // FillCB writes words up to index 87 (temporal drive state 44-47; boost activation rule 48-51; starfield balancing
    // 52-65; panel clock 66-71; the boost's zone rule 72-74 (C12b); 75 unused — the glow fill's switch until its removal
    // 2026-10-07; 76/77 the zone lattice's extent (fractional pitch, 2026-10-19), 78 pad, 79 the run mode; 80-84 the zone
    // statistic of an FLD5 file (P10, 2026-12-15), 85/86 the fused star graph, 87 the starfield's span (FaldStarSpan of
    // the areaHi in effect, 2026-12-16); word 31 = transfer, 34 = boost step count, 35 = starfield
    // on, 43 = sdrGamma); the HLSL cbuffer FaldCB declares 22 float4 rows. Words 0-75 are the 304-byte buffer of the
    // pre-fractional-pitch shader (tests/fald_shader_legacy.h reads exactly those), 0-79 the 320-byte one before FLD5.
    CHECK(FALD_CB_BYTES == 352u);
    CHECK(FALD_CB_BYTES % 16 == 0);
}

TEST_CASE("FALD starfield balancing: defaults follow the DLC reference and the clamp keeps every range") {
    // dlc/fald/starfield.py StarfieldParams (DLC tests/test_fald_transfer.py pins the same numbers against types.h)
    FaldStarfieldSettings d;
    CHECK_FALSE(d.enabled);                                     // experimental: default OFF
    CHECK(d.autoTune);                                          // STAR TUNING: AUTO (the numbers below are then stored only)
    CHECK(FaldStarIsV1Defaults(d.keepNits, d.evenReach, d.areaLo, d.areaHi, d.reach));
    CHECK(d.even == 0.8f); CHECK(d.targetGain == 1.0f); CHECK(d.evenReach == 8u);
    CHECK(d.targetSigma == 0.0f);                               // round 7: the geometric mean (the spread term is a tunable), even 0.8
    CHECK(d.keepNits == 100.0f);                                // ... and an absolute floor: no haze to fix below ~100 nits
    CHECK(d.capNits == 0.0f); CHECK(d.strength == 1.0f); CHECK(d.areaLo == 40.0f); CHECK(d.areaHi == 160.0f);
    CHECK(d.peakHi == 0.0f); CHECK(d.reach == 2u); CHECK(d.nbLo == 0.15f); CHECK(d.nbHi == 0.30f);
    FaldStarfieldSettings same = d;
    FaldStarfieldClamp(same);                                   // the defaults are inside every range
    CHECK(same.even == d.even); CHECK(same.targetGain == d.targetGain); CHECK(same.evenReach == d.evenReach);
    CHECK(same.areaLo == d.areaLo); CHECK(same.areaHi == d.areaHi); CHECK(same.reach == d.reach);
    CHECK(same.nbLo == d.nbLo); CHECK(same.nbHi == d.nbHi);

    FaldStarfieldSettings s;
    s.enabled = true;
    s.even = 3.0f; s.targetGain = 0.0f; s.evenReach = 99; s.capNits = 1.0e9f; s.strength = 7.0f;
    s.targetSigma = 9.0f; s.keepNits = 50000.0f;
    s.areaLo = 500.0f; s.areaHi = 100.0f; s.peakHi = -5.0f; s.reach = 40; s.nbLo = 0.8f; s.nbHi = 0.2f;
    FaldStarfieldClamp(s);
    CHECK(s.enabled);                                           // the clamp never touches the switch
    CHECK(s.autoTune);                                          // ... nor STAR TUNING
    CHECK(s.even == 1.0f); CHECK(s.targetGain == 0.05f); CHECK(s.targetSigma == 4.0f); CHECK(s.keepNits == 10000.0f);
    CHECK(s.evenReach == FALD_STAR_EVEN_REACH_MAX); CHECK(FALD_STAR_EVEN_REACH_MAX == 12u);
    CHECK(s.capNits == 10000.0f); CHECK(s.strength == 1.0f);
    CHECK(s.areaLo == 500.0f); CHECK(s.areaHi == 500.0f);       // the pair stays ordered (hi >= lo)
    CHECK(s.peakHi == 0.0f);
    CHECK(s.reach == FALD_STAR_REACH_MAX); CHECK(FALD_STAR_REACH_MAX == 4u);
    CHECK(s.nbLo == 0.8f); CHECK(s.nbHi == 0.8f);
    s.targetGain = 5.0f; s.even = std::nanf(""); s.nbLo = std::nanf(""); s.targetSigma = -2.0f;
    FaldStarfieldClamp(s);
    CHECK(s.targetGain == 2.0f);
    CHECK(s.targetSigma == 0.0f);
    CHECK(s.even == 0.8f);                                      // NaN -> the default
    CHECK(s.nbLo == 0.15f);
    CHECK(s.nbHi == 0.8f);
}

// The starfield's AUTO resolver (shared/fald_starfield.h). The expected numbers were computed outside this code (the
// formula in double, in Python) and are what DLC's twin, dlc/fald/starfield.py resolve_auto, must give too.
TEST_CASE("FALD starfield AUTO: every panel archetype resolves to its numbers") {
    struct Case {
        const char* name;
        uint32_t cols, rows, latW, latH;
        float area0, tmin, white;
        float lo, hi;
        uint32_t even;
        float keep;
        uint32_t span;
    };
    const Case cases[] = {
        // the PA32UCXR's own files give the v1 constants, HDR and SDR (SDR: 0.82 x white lies just under 100 nits)
        { "PA32UCXR HDR", 48, 48, 3840, 2160, 1150.0f, 0.00101696f, 1842.0f, 40, 160, 8, 100, 12 },
        { "PA32UCXR SDR", 48, 48, 3840, 2160, 433.1324f, 0.00129697f, 121.89873f, 40, 160, 8, 100, 12 },
        { "16x9 IPS TV", 16, 9, 3840, 2160, 18000.0f, 0.002f, 1000.0f, 160, 640, 2, 100, 25 },
        { "16x9 IPS TV, SDR 300", 16, 9, 3840, 2160, 18000.0f, 0.002f, 300.0f, 160, 640, 2, 110, 25 },
        { "32x18 VA", 32, 18, 3840, 2160, 4500.0f, 0.00025f, 1400.0f, 80, 320, 4, 1150, 17 },
        { "32x18 VA, SDR 120", 32, 18, 3840, 2160, 4500.0f, 0.00025f, 120.0f, 80, 320, 4, 100, 17 },
        { "96x54 dense", 96, 54, 3840, 2160, 300.0f, 0.001f, 1600.0f, 27, 107, 12, 115, 10 },
        { "48x24 at 1440p", 48, 24, 2560, 1440, 1024.0f, 0.0009f, 1200.0f, 38, 151, 6, 165, 12 },
        { "no leakage", 48, 48, 3840, 2160, 1150.0f, 0.0f, 1842.0f, 40, 160, 8, 1510, 12 },
        { "a hair of leakage: no jump", 48, 48, 3840, 2160, 1150.0f, 1e-9f, 1842.0f, 40, 160, 8, 1510, 12 },
        { "negative leakage reads as none", 48, 48, 3840, 2160, 1150.0f, -1.0f, 1842.0f, 40, 160, 8, 1510, 12 },
        { "absurd leakage", 48, 48, 3840, 2160, 1150.0f, 1e9f, 1842.0f, 40, 160, 8, 100, 12 },
        { "SDR white 80: KEEP stays under white", 48, 48, 3840, 2160, 433.0f, 0.0013f, 80.0f, 40, 160, 8, 65, 12 },
        { "512x512", 512, 512, 3840, 2160, 10.0f, 0.001f, 1000.0f, 8, 12, 12, 155, 4 },
        { "4x2", 4, 2, 3840, 2160, 3.0e5f, 0.002f, 600.0f, 256, 1024, 2, 100, 31 },
    };
    for (const Case& c : cases) {
        CAPTURE(std::string(c.name));
        FaldStarPanelFacts f;
        f.valid = true;
        f.cols = c.cols; f.rows = c.rows; f.latW = c.latW; f.latH = c.latH;
        f.halfRing = 2;
        f.area0 = c.area0; f.tmin = c.tmin; f.white = c.white;
        const FaldStarResolved r = FaldStarfieldResolve(f);
        CHECK(r.areaLo == c.lo); CHECK(r.areaHi == c.hi);
        CHECK(r.reach == 2u); CHECK(r.evenReach == c.even);
        CHECK(r.keepNits == c.keep); CHECK(r.span == c.span);
        CHECK(r.span == FaldStarSpan(r.areaHi));
        // what the resolver gives is inside every range: the clamp both hosts run afterwards changes nothing
        FaldStarfieldSettings s;
        s.areaLo = r.areaLo; s.areaHi = r.areaHi; s.reach = r.reach; s.evenReach = r.evenReach; s.keepNits = r.keepNits;
        FaldStarfieldClamp(s);
        CHECK(s.areaLo == r.areaLo); CHECK(s.areaHi == r.areaHi); CHECK(s.reach == r.reach);
        CHECK(s.evenReach == r.evenReach); CHECK(s.keepNits == r.keepNits);
    }
}

TEST_CASE("FALD starfield AUTO: unusable facts give the v1 numbers, the spread ring is clamped to 1..4") {
    FaldStarPanelFacts ok;
    ok.valid = true;
    ok.cols = 16; ok.rows = 9; ok.latW = 3840; ok.latH = 2160;
    ok.halfRing = 3; ok.area0 = 18000.0f; ok.tmin = 0.002f; ok.white = 300.0f;
    REQUIRE(FaldStarfieldResolve(ok).areaHi == 640.0f);
    auto isV1 = [](const FaldStarPanelFacts& f) {
        const FaldStarResolved r = FaldStarfieldResolve(f);
        return FaldStarIsV1Defaults(r.keepNits, r.evenReach, r.areaLo, r.areaHi, r.reach) && r.span == 12u;
    };
    CHECK_FALSE(isV1(ok));
    CHECK(isV1(FaldStarPanelFacts{}));                          // no file
    auto with = [&](auto&& change) { FaldStarPanelFacts f = ok; change(f); return f; };
    CHECK(isV1(with([](FaldStarPanelFacts& f) { f.valid = false; })));
    CHECK(isV1(with([](FaldStarPanelFacts& f) { f.cols = 0; })));
    CHECK(isV1(with([](FaldStarPanelFacts& f) { f.rows = 0; })));
    CHECK(isV1(with([](FaldStarPanelFacts& f) { f.latW = 0; })));
    CHECK(isV1(with([](FaldStarPanelFacts& f) { f.latH = 0; })));
    CHECK(isV1(with([](FaldStarPanelFacts& f) { f.white = 0.0f; })));
    CHECK(isV1(with([](FaldStarPanelFacts& f) { f.white = std::nanf(""); })));
    CHECK(isV1(with([](FaldStarPanelFacts& f) { f.area0 = 0.0f; })));
    CHECK(isV1(with([](FaldStarPanelFacts& f) { f.area0 = std::nanf(""); })));
    struct Ring { uint32_t half, reach; };
    for (const Ring& c : { Ring{ 0, 1 }, Ring{ 1, 1 }, Ring{ 2, 2 }, Ring{ 3, 3 }, Ring{ 4, 4 }, Ring{ 5, 4 }, Ring{ 64, 4 } }) {
        CAPTURE(c.half);
        CHECK(FaldStarfieldResolve(with([&](FaldStarPanelFacts& f) { f.halfRing = c.half; })).reach == c.reach);
    }
}

TEST_CASE("FALD starfield AUTO: the spread's half-light ring") {
    // sub 1, a 5 x 3 kernel (reach 2 columns, 1 row): ring 0 = the centre, ring 1 = the 8 around it, ring 2 = the outer columns
    auto kernel = [](float r0, float r1, float r2) {
        std::vector<float> k(15, r1 / 8.0f);
        k[7] = r0;
        for (int j = 0; j < 3; j++) k[j * 5] = k[j * 5 + 4] = r2 / 6.0f;
        return k;
    };
    auto ring = [](const std::vector<float>& k, uint32_t sub = 1) { return FaldStarHalfRing(k.data(), k.size(), sub, 2, 1); };
    CHECK(ring(kernel(0.5f, 0.3f, 0.2f)) == 0u);
    CHECK(ring(kernel(0.25f, 0.5f, 0.25f)) == 1u);
    CHECK(ring(kernel(0.125f, 0.125f, 0.75f)) == 2u);
    CHECK(ring(kernel(5.0f, 3.0f, 2.0f)) == 0u);                // a share of the sum, not a level
    // every sub-offset counts: sub 2 = four slices; only the first holds a tight kernel, the others spread wide
    std::vector<float> four = kernel(1.0f, 0.0f, 0.0f);
    for (int s = 1; s < 4; s++) {
        const std::vector<float> w = kernel(0.0f, 0.0f, 1.0f);
        four.insert(four.end(), w.begin(), w.end());
    }
    CHECK(ring(four, 2) == 2u);
    CHECK(FaldStarHalfRing(four.data(), 15, 1, 2, 1) == 0u);    // the first slice alone
    // rows and columns alike: the same weights transposed
    std::vector<float> tall(15, 0.0f);
    tall[0 * 3 + 1] = 1.0f;                                     // 3 wide, 5 high: two rows up
    CHECK(FaldStarHalfRing(tall.data(), tall.size(), 1, 1, 2) == 2u);
    // nothing to read: the v1 reach
    const std::vector<float> k = kernel(1.0f, 0.0f, 0.0f);
    CHECK(FaldStarHalfRing(nullptr, 15, 1, 2, 1) == 2u);
    CHECK(FaldStarHalfRing(k.data(), 0, 1, 2, 1) == 2u);
    CHECK(FaldStarHalfRing(k.data(), 14, 1, 2, 1) == 2u);       // one tap short
    CHECK(FaldStarHalfRing(k.data(), 15, 2, 2, 1) == 2u);       // sub 2 needs four slices
    CHECK(FaldStarHalfRing(k.data(), 15, 0, 2, 1) == 2u);
    CHECK(FaldStarHalfRing(k.data(), 15, 0xFFFFFFFFu, 2, 1) == 2u);
    CHECK(FaldStarHalfRing(k.data(), 15, 1, FALD_STAR_RINGS_MAX, 1) == 2u);
    CHECK(ring(std::vector<float>(15, 0.0f)) == 2u);            // an empty table
    CHECK(ring(std::vector<float>(15, std::nanf(""))) == 2u);
}

TEST_CASE("FALD starfield AUTO: the span follows areaHi, 4..31 px") {
    struct Span { float areaHi; uint32_t px; };
    const float inf = std::numeric_limits<float>::infinity();
    for (const Span& s : { Span{ 160, 12 }, Span{ 640, 25 }, Span{ 320, 17 }, Span{ 107, 10 }, Span{ 1024, 31 }, Span{ 961, 31 },
                           Span{ 960, 30 }, Span{ 25, 5 }, Span{ 24.9f, 4 }, Span{ 12, 4 }, Span{ 0, 4 }, Span{ -5, 4 },
                           Span{ 1.0e6f, 31 }, Span{ inf, 31 }, Span{ std::nanf(""), 4 } }) {
        CAPTURE(s.areaHi);
        CHECK(FaldStarSpan(s.areaHi) == s.px);
    }
}

TEST_CASE("FALD starfield AUTO: the v1 defaults are recognised, any one number moved is not") {
    CHECK(FaldStarIsV1Defaults(100.0f, 8, 40.0f, 160.0f, 2));
    CHECK(FaldStarIsV1Defaults(100.0005f, 8, 39.9995f, 160.0005f, 2));   // an INI's rounding
    CHECK_FALSE(FaldStarIsV1Defaults(120.0f, 8, 40.0f, 160.0f, 2));
    CHECK_FALSE(FaldStarIsV1Defaults(100.0f, 4, 40.0f, 160.0f, 2));
    CHECK_FALSE(FaldStarIsV1Defaults(100.0f, 8, 30.0f, 160.0f, 2));
    CHECK_FALSE(FaldStarIsV1Defaults(100.0f, 8, 40.0f, 200.0f, 2));
    CHECK_FALSE(FaldStarIsV1Defaults(100.0f, 8, 40.0f, 160.0f, 3));
    CHECK_FALSE(FaldStarIsV1Defaults(std::nanf(""), 8, 40.0f, 160.0f, 2));
}

TEST_CASE("FALD starfield AUTO: the facts of a panel file, cached by the file's stamp") {
    CHECK_FALSE(FaldStarPanelFactsFrom(FaldPanelParams{}).valid);        // params that were never loaded
    Image im = Image::Valid();
    FaldTempFile tf(L"test_fald_starfacts.bin");
    _wremove(tf.path.c_str());
    CHECK_FALSE(act::FaldStarFactsForFile(tf.path).valid);               // not there
    CHECK_FALSE(act::FaldStarFactsForFile(L"").valid);

    WriteBytes(tf.path, im.Bytes());
    FaldPanelParams p; std::string err;
    REQUIRE(LoadFaldPanelParams(tf.path, p, err));
    const FaldStarPanelFacts want = FaldStarPanelFactsFrom(p);
    REQUIRE(want.valid);
    CHECK(want.cols == 2u); CHECK(want.rows == 2u); CHECK(want.latW == 160u); CHECK(want.latH == 90u);
    CHECK(want.white == 1842.0f); CHECK(want.area0 == 1150.0f); CHECK(want.tmin == 0.001f);
    CHECK(want.halfRing == 1u);                                          // reach 1: the whole light lies within ring 1
    for (int again = 0; again < 2; again++) {
        const FaldStarPanelFacts got = act::FaldStarFactsForFile(tf.path);
        REQUIRE(got.valid);
        CHECK(got.cols == want.cols); CHECK(got.latH == want.latH); CHECK(got.halfRing == want.halfRing);
        CHECK(got.white == want.white); CHECK(got.area0 == want.area0); CHECK(got.tmin == want.tmin);
    }
    // re-exported in place, one curve entry longer: another size, so the stamp differs whatever the clock's resolution
    im.SetF(13, 900.0f);
    im.header[12] = 17;
    im.curve.push_back(1.0f);
    WriteBytes(tf.path, im.Bytes());
    const FaldStarPanelFacts after = act::FaldStarFactsForFile(tf.path);
    REQUIRE(after.valid);
    CHECK(after.white == 900.0f);
    // no longer a panel file: invalid, whatever was cached for the path
    WriteBytes(tf.path, { 'n', 'o' });
    CHECK_FALSE(act::FaldStarFactsForFile(tf.path).valid);
    WriteBytes(tf.path, Image::Valid().Bytes());
    const FaldStarPanelFacts back = act::FaldStarFactsForFile(tf.path);
    CHECK(back.valid);
    CHECK(back.white == 1842.0f);
    _wremove(tf.path.c_str());
    CHECK_FALSE(act::FaldStarFactsForFile(tf.path).valid);               // gone: no stale answer
}

TEST_CASE("FALD temporal drive state: settle pending and layer-idle reset (no D3D needed)") {
    MonitorContext ctx;
    CHECK_FALSE(FaldSettlePending(&ctx));                      // no resources
    FaldResources* r = new FaldResources();
    ctx.fald = r;
    r->valid = true; r->temporalMode = FALD_TEMPORAL_PANEL; r->settleLeft = 3; r->stateValid = true;
    CHECK(FaldSettlePending(&ctx));
    r->temporalMode = FALD_TEMPORAL_OFF;
    CHECK_FALSE(FaldSettlePending(&ctx));                      // off: never a settle frame
    r->temporalMode = FALD_TEMPORAL_PANEL; r->valid = false;
    CHECK_FALSE(FaldSettlePending(&ctx));                      // refused / not built
    r->valid = true;
    CHECK(FaldSettlePending(&ctx));
    FaldLayerIdle(&ctx);                                       // the layer did not run: state and hold are void
    CHECK_FALSE(r->stateValid);
    CHECK(r->settleLeft == 0u);
    CHECK_FALSE(FaldSettlePending(&ctx));
    ctx.fald = nullptr;
    delete r;
    FaldLayerIdle(&ctx);                                       // tolerates a monitor without resources
}

TEST_CASE("FALD panel clock: tick counting for both parities, k = 1..5") {
    // dlc/fald/paneltime.py clock_ticks (DLC tests/test_fald_paneltime.py pins the same numbers): clock p ticks at refresh
    // n when (n + p) is even; tTrue = ticks in nA+1 .. nA+k, tEst = ticks in nA+1 .. nA+k-1
    for (unsigned int p = 0; p < 2u; p++)
        for (unsigned long long nA = 0; nA < 7ull; nA++)
            for (unsigned int k = 1; k <= 5u; k++) {
                unsigned int wantTrue = 0, wantEst = 0;
                for (unsigned long long n = nA + 1; n <= nA + k; n++)
                    if (((n + p) % 2ull) == 0ull) { wantTrue++; if (n < nA + k) wantEst++; }
                unsigned int tTrue = 99, tEst = 99;
                FaldPanelClockTicks(nA, k, p, tTrue, tEst);
                CAPTURE(p); CAPTURE(nA); CAPTURE(k);
                CHECK(tTrue == wantTrue);
                CHECK(tEst == wantEst);
            }
    unsigned int a = 0, b = 0;
    FaldPanelClockTicks(0, 1, 0, a, b); CHECK(a == 0u); CHECK(b == 0u);
    FaldPanelClockTicks(0, 1, 1, a, b); CHECK(a == 1u); CHECK(b == 0u);
    FaldPanelClockTicks(0, 2, 0, a, b); CHECK(a == 1u); CHECK(b == 0u);
    FaldPanelClockTicks(0, 2, 1, a, b); CHECK(a == 1u); CHECK(b == 1u);
    FaldPanelClockTicks(3, 5, 0, a, b); CHECK(a == 3u); CHECK(b == 2u);
    FaldPanelClockTicks(3, 5, 1, a, b); CHECK(a == 2u); CHECK(b == 2u);
    FaldPanelClockTicks(1ull << 40, 3, 1, a, b); CHECK(a + b >= 2u);   // a long-running index does not overflow
    // k = 1: exactly one of the two clocks ticks; an even k: both tick k / 2 times
    for (unsigned long long nA = 0; nA < 6ull; nA++) {
        unsigned int t0 = 0, t1 = 0, e = 0;
        FaldPanelClockTicks(nA, 1, 0, t0, e); FaldPanelClockTicks(nA, 1, 1, t1, e);
        CHECK(t0 + t1 == 1u);
        FaldPanelClockTicks(nA, 4, 0, t0, e); FaldPanelClockTicks(nA, 4, 1, t1, e);
        CHECK(t0 == 2u); CHECK(t1 == 2u);
    }
}

TEST_CASE("FALD panel clock: blend factors are k single refreshes in one step; weights follow the parity") {
    float f[4], w[2];
    FaldPanelClockFactors(0, 1, 0.72f, -1, f, w);             // DLC gpuemu.clock_factors32 pins the same numbers
    CHECK(f[0] == 0.0f); CHECK(f[1] == 0.0f); CHECK(f[2] == doctest::Approx(0.72f)); CHECK(f[3] == 0.0f);
    CHECK(w[0] == 0.5f); CHECK(w[1] == 0.5f);                 // unknown parity: the mean of both clocks
    FaldPanelClockFactors(0, 2, 0.72f, 0, f, w);
    CHECK(f[0] == doctest::Approx(0.72f)); CHECK(f[1] == 0.0f); CHECK(f[2] == doctest::Approx(0.72f)); CHECK(f[3] == doctest::Approx(0.72f));
    CHECK(w[0] == 1.0f); CHECK(w[1] == 0.0f);
    FaldPanelClockFactors(0, 5, 0.72f, 1, f, w);
    CHECK(f[0] == doctest::Approx(0.9216f)); CHECK(f[1] == doctest::Approx(0.9216f));
    CHECK(f[2] == doctest::Approx(0.978048f)); CHECK(f[3] == doctest::Approx(0.9216f));
    CHECK(w[0] == 0.0f); CHECK(w[1] == 1.0f);
    FaldPanelClockFactors(0, 2, 9.0f, 7, f, w);               // closure clamped to 1, an unknown parity value = unknown
    CHECK(f[0] == 1.0f); CHECK(w[0] == 0.5f);
    // against the law stepped one refresh at a time (dlc/fald/paneltime.py PanelClock), both parities, k = 1..5
    for (int p = 0; p < 2; p++) {
        double s = 0.2, sPrevRefresh = 0.2;                    // LED state of the last refresh and of the one before
        double dPrev = 0.2;
        unsigned long long n = 0;
        const double targets[] = { 1.0, 0.1, 0.6, 0.6, 0.0, 0.9, 0.3, 1.0, 0.5, 0.2 };
        const unsigned int ks[] = { 1, 2, 3, 4, 5, 1, 1, 2, 5, 3 };
        for (int i = 0; i < 10; i++) {
            const unsigned int k = ks[i];
            FaldPanelClockFactors(n, k, 0.72f, p, f, w);
            const double gotTrue = s + (double)f[2 * p] * (dPrev - s), gotEst = s + (double)f[2 * p + 1] * (dPrev - s);
            for (unsigned long long m = n + 1; m <= n + k; m++) {
                sPrevRefresh = s;
                if (((m + (unsigned long long)p) % 2ull) == 0ull) s += 0.72 * (dPrev - s);
            }
            CAPTURE(p); CAPTURE(i);
            CHECK(gotTrue == doctest::Approx(s).epsilon(1e-5));
            CHECK(gotEst == doctest::Approx(sPrevRefresh).epsilon(1e-5));
            n += k; dPrev = targets[i];
        }
    }
}

namespace {
// Drives the pure per-run bookkeeping with run times in ms (100-ns QPC ticks); returns k per run (the seeding runs: 0).
struct ClockSim {
    FaldResources r;
    long long freq = 10000000;
    std::vector<unsigned long long> k;
    std::vector<char> seeded;
    void run(const std::vector<double>& timesMs, float nominalPeriodMs) {
        k.clear(); seeded.clear();
        for (double t : timesMs) {
            const bool s = FaldPanelClockStep(&r, 7000000000ll + (long long)(t * 1.0e4 + 0.5), freq, 0.72f, -1, nominalPeriodMs);
            seeded.push_back(s ? 1 : 0); k.push_back(r.clkElapsed);
        }
    }
};
struct Lcg {                                                     // deterministic jitter, uniform in [-amp, amp]
    uint32_t s;
    explicit Lcg(uint32_t seed) : s(seed) {}
    double next(double amp) { s = s * 1664525u + 1013904223u; return ((double)(s >> 8) / 16777216.0 - 0.5) * 2.0 * amp; }
};
}  // namespace

TEST_CASE("FALD panel clock: the refresh grid locks to the runs - real period off nominal, seed offsets, 2x loop, stalls") {
    // The TRUTH is generated with a real period that differs from the model's nominal one (the mode description's): an
    // unlocked grid drifts onto the rounding boundary and dithers k = 0 / 2 for tens of seconds (review round 2).
    // A: 10 simulated minutes of vblank-locked runs, +-2 ms run jitter, every run one refresh after the other
    for (double hz : { 60.0, 47.952 })
        for (double ppm : { 20.0, 100.0, 1000.0, -1000.0 }) {
            const double nominal = 1000.0 / hz, real = nominal * (1.0 + ppm * 1.0e-6);
            const int N = (int)(hz * 600.0);
            Lcg rng(17u + (uint32_t)ppm);
            std::vector<double> t((size_t)N);
            for (int i = 0; i < N; i++) t[(size_t)i] = (double)i * real + 3.0 + rng.next(2.0);
            ClockSim sim; sim.run(t, (float)nominal);
            int wrong = 0;
            for (int i = 1; i < N; i++) if (sim.k[(size_t)i] != 1ull) wrong++;
            CAPTURE(hz); CAPTURE(ppm); CAPTURE(wrong);
            CHECK((double)wrong <= 0.005 * (double)N);
            CHECK(sim.r.clkIndex + (unsigned long long)wrong >= (unsigned long long)(N - 1));   // no drift of the index either
            CHECK(std::fabs(sim.r.clkResidual) < 0.25);              // the run phase sits near the grid centre, far from +-0.5
        }
    // B: the seeding run came later in its cycle than the content runs (a settle / re-process run seeds): half a period
    // off = exactly on the old rounding boundary. Recovers within 1 s, <= 0.5 % wrong afterwards.
    for (int c = 0; c < 2; c++) {
        const double hz = c == 0 ? 60.0 : 120.0, off = c == 0 ? 8.0 : 4.0, jit = c == 0 ? 2.0 : 1.0;
        const double T = 1000.0 / hz; const int N = (int)(hz * 600.0);
        Lcg rng(99u + (uint32_t)c);
        std::vector<double> t((size_t)N);
        for (int i = 0; i < N; i++) t[(size_t)i] = (double)i * T + 3.0 + rng.next(jit);
        t[0] += off;
        ClockSim sim; sim.run(t, (float)T);
        int wrongFirst = 0, wrongAfter = 0;
        for (int i = 1; i < N; i++) if (sim.k[(size_t)i] != 1ull) { if (i < (int)hz) wrongFirst++; else wrongAfter++; }
        CAPTURE(hz); CAPTURE(wrongFirst); CAPTURE(wrongAfter);
        CHECK(wrongFirst <= 3);                                       // the first step is ambiguous by construction
        CHECK((double)wrongAfter <= 0.005 * (double)N);
    }
    // C: the render loop runs TWICE per refresh of this monitor (a faster display elsewhere on the desktop paces it).
    // Runs on every iteration: after lock a STABLE 1 / 0 alternation, never 2, whichever iteration seeded. Content on
    // every 2nd iteration only, seeded on the OTHER one: k = 1 throughout after the first second.
    {
        const double T = 1000.0 / 60.0;
        for (int start = 0; start < 2; start++) {
            Lcg rng(5u + (uint32_t)start);
            std::vector<double> all, content;
            for (int i = start; i < 120 * 600; i++) all.push_back((double)i * (T / 2.0) + 1.5 + rng.next(1.0));
            ClockSim sim; sim.run(all, (float)T);
            bool stable = true; unsigned long long sum = 0;
            for (size_t i = 241; i < sim.k.size(); i++) {
                if (sim.k[i] > 1ull || sim.k[i] + sim.k[i - 1] != 1ull) stable = false;
                sum += sim.k[i];
            }
            CAPTURE(start);
            CHECK(stable);
            CHECK(sum * 2ull + 2ull >= (unsigned long long)(sim.k.size() - 241)); // the model clock runs at the PANEL's rate
            content.push_back(all[1]);                                // seeded on an off iteration ...
            for (size_t i = 2; i < all.size(); i += 2) content.push_back(all[i]);   // ... content on the others
            ClockSim sim2; sim2.run(content, (float)T);
            bool ones = true;
            for (size_t i = 60; i < sim2.k.size(); i++) if (sim2.k[i] != 1ull) ones = false;
            CHECK(ones);
        }
    }
    // D: isolated 40-ms render stalls (every 5 s): the stalled run gets the right k (3: two refreshes were skipped), the
    // grid stays locked (every other run k = 1). 24-fps video (3:2 at 60 Hz) keeps its 3 / 2 cadence, 100 ppm off.
    {
        const double T = 1000.0 / 60.0;
        Lcg rng(31u);
        std::vector<double> t; std::vector<long long> shown;
        for (long long i = 0; i < 60ll * 600ll;) {
            const bool stall = (i % 300ll) == 299ll;
            const double run = (double)i * T + 3.0 + (stall ? 40.0 + rng.next(1.0) : rng.next(2.0));
            const long long idx = stall ? (long long)std::floor(((double)i * T + 43.0) / T) : i;
            t.push_back(run); shown.push_back(idx);
            i = idx + 1;
        }
        ClockSim sim; sim.run(t, (float)T);
        int wrong = 0, stalls = 0;
        for (size_t i = 1; i < t.size(); i++) {
            const unsigned long long truth = (unsigned long long)(shown[i] - shown[i - 1]);
            if (truth > 1ull) { stalls++; CHECK(truth == 3ull); }
            if (sim.k[i] != truth) wrong++;
        }
        CHECK(stalls >= 100);
        CHECK(wrong == 0);
        std::vector<double> film; std::vector<long long> vb;
        long long n = 0;
        for (int i = 0; i < 24 * 600; i++) { n += (i % 2) ? 2 : 3; vb.push_back(n); film.push_back((double)n * T * 1.0001 + 3.0 + rng.next(2.0)); }
        ClockSim sim3; sim3.run(film, (float)T);
        int wrongFilm = 0;
        for (size_t i = 1; i < film.size(); i++) if (sim3.k[i] != (unsigned long long)(vb[i] - vb[i - 1])) wrongFilm++;
        CHECK(wrongFilm == 0);
    }
    // E: bounded state and odd clocks. Two simulated hours: the stored times are rebased (small), k stays right; time a
    // little backwards = k 0, far backwards / an unusable period or frequency = a re-seed, never a huge k.
    {
        const double T = 1000.0 / 60.0;
        Lcg rng(77u);
        ClockSim sim;
        int wrong = 0;
        double lastT = 0.0;
        for (int i = 0; i < 60 * 7200; i++) {
            const double t = (double)i * T * 1.00005 + 3.0 + rng.next(2.0);
            lastT = t;
            const bool s = FaldPanelClockStep(&sim.r, 7000000000ll + (long long)(t * 1.0e4 + 0.5), sim.freq, 0.72f, -1, (float)T);
            if (i > 0 && (s || sim.r.clkElapsed != 1ull)) wrong++;
            if (sim.r.clkGridMs > 3.7e6 || sim.r.clkTimeMs > 3.7e6) { wrong += 1000000; break; }
        }
        CHECK(wrong == 0);
        CHECK(sim.r.clkIndex == (unsigned long long)(60 * 7200 - 1));
        const long long last = 7000000000ll + (long long)(lastT * 1.0e4 + 0.5);                   // the final run's time
        CHECK_FALSE(FaldPanelClockStep(&sim.r, last - 50000ll, sim.freq, 0.72f, -1, (float)T));   // 5 ms back: the same refresh
        CHECK(sim.r.clkElapsed == 0ull);
        CHECK(FaldPanelClockStep(&sim.r, last - 100000000ll, sim.freq, 0.72f, -1, (float)T));     // 10 s back: start over
        CHECK(sim.r.clkIndex == 0ull);
        CHECK(FaldPanelClockStep(&sim.r, last, 0, 0.72f, -1, (float)T));                          // no QPC frequency
        CHECK(FaldPanelClockStep(&sim.r, last + 170000ll, sim.freq, 0.72f, -1, 0.0f));            // no period
        CHECK(sim.r.clkElapsed == 0ull);
    }
    // more than 64 elapsed refreshes: the blends are EXACTLY 1 (settled on the previous frame), whatever the closure
    float f[4], w[2];
    FaldPanelClockFactors(10, 65, 0.05f, -1, f, w);
    CHECK(f[0] == 1.0f); CHECK(f[1] == 1.0f); CHECK(f[2] == 1.0f); CHECK(f[3] == 1.0f); CHECK(w[0] == 0.5f);
    FaldPanelClockFactors(10, 1000000ull, 0.72f, 1, f, w);
    CHECK(f[0] == 1.0f); CHECK(f[3] == 1.0f); CHECK(w[1] == 1.0f);
    FaldPanelClockFactors(10, 64, 0.05f, -1, f, w);             // 64 itself is still counted: 32 ticks of 5 %
    CHECK(f[0] < 0.81f); CHECK(f[0] > 0.80f);
    CHECK(FALD_CLOCK_MAX_REFRESHES == 64u);
}

TEST_CASE("FALD panel clock: what a run does with the step's result - the k = 0 rules and the settle hold per refresh") {
    // k = 0 (a second run inside one refresh): no clock pass, but the kernels still read the clock's maps (the previous
    // run's) and this frame's round-1 drives still become the next target
    FaldClockPlan p = FaldPanelClockPlan(false, 0);
    CHECK_FALSE(p.runPass); CHECK(p.bindMaps); CHECK_FALSE(p.seedStates); CHECK(p.commitPrev);
    p = FaldPanelClockPlan(false, 3);
    CHECK(p.runPass); CHECK(p.bindMaps); CHECK_FALSE(p.seedStates); CHECK(p.commitPrev);
    p = FaldPanelClockPlan(true, 0);                             // a seeding run: the stateless layer, both clocks <- this frame
    CHECK_FALSE(p.runPass); CHECK_FALSE(p.bindMaps); CHECK(p.seedStates); CHECK(p.commitPrev);
    // the settle hold is paid in ELAPSED REFRESHES: a loop running twice per refresh holds for twice as many runs
    FaldResources r;
    const unsigned int hold = FaldPanelClockSettleFrames(0.72f);
    const long long freq = 10000000;
    const double T = 1000.0 / 60.0;
    FaldPanelClockStep(&r, 9000000000ll, freq, 0.72f, -1, (float)T);
    FaldSettleAccount(&r, true, hold);                     // new content re-arms
    CHECK(r.settleLeft == hold);
    unsigned int runs = 0; unsigned long long refreshes = 0;
    while (r.settleLeft > 0u && runs < 1000u) {
        runs++;
        FaldPanelClockStep(&r, 9000000000ll + (long long)(((double)runs * (T / 2.0) + 1.0) * 1.0e4), freq, 0.72f, -1, (float)T);
        refreshes += r.clkSeeded ? 0ull : r.clkElapsed;
        FaldSettleAccount(&r, false, hold);
    }
    CHECK(refreshes >= (unsigned long long)hold); CHECK(refreshes <= (unsigned long long)hold + 1ull);   // 14 refreshes ...
    CHECK(runs >= 2u * hold - 4u); CHECK(runs <= 2u * hold + 4u);   // ... = about 28 runs, not 14
    r.settleLeft = hold; r.clkElapsed = 0;
    FaldSettleAccount(&r, false, hold); CHECK(r.settleLeft == hold);          // k = 0 pays nothing
    r.clkElapsed = 3; FaldSettleAccount(&r, false, hold); CHECK(r.settleLeft == hold - 3u);
    r.clkElapsed = 500; FaldSettleAccount(&r, false, hold); CHECK(r.settleLeft == 0u);   // one slow run pays it all
    FaldSettleAccount(&r, false, hold); CHECK(r.settleLeft == 0u);
    // a hold lowered mid-way clamps
    r.settleLeft = 40; r.clkElapsed = 0; FaldSettleAccount(&r, false, 30u); CHECK(r.settleLeft == 30u);
    FaldSettleAccount(&r, true, 12u); CHECK(r.settleLeft == 12u);
}

TEST_CASE("FALD panel clock: per-run bookkeeping - seeding, k = 0, long pause, reset origins (no D3D needed)") {
    FaldResources r;
    const long long freq = 10000000;                             // 100-ns QPC ticks
    auto at = [freq](double ms) { return 5000000000ll + (long long)(ms * (double)freq / 1000.0); };
    const float P = 16.667f;
    CHECK(FaldPanelClockStep(&r, at(0.0), freq, 0.72f, -1, P));  // no state: seeds, the grid starts at this run
    CHECK(r.stateValid); CHECK(r.clkSeeded); CHECK(r.clkIndex == 0ull); CHECK(r.clkElapsed == 0ull);
    CHECK(r.clkOriginQpc == at(0.0)); CHECK(r.clkW[0] == 0.5f);
    CHECK(FaldPanelClockStep(&r, at(5.0), freq, 0.72f, -1, P));  // still inside the seeding refresh: re-seeds, the origin stays
    CHECK(r.clkOriginQpc == at(0.0)); CHECK(r.clkIndex == 0ull);
    CHECK_FALSE(FaldPanelClockStep(&r, at(17.0), freq, 0.72f, -1, P));
    CHECK(r.clkElapsed == 1ull); CHECK(r.clkIndex == 1ull); CHECK_FALSE(r.clkSeeded);
    CHECK(r.clkFactor[0] == 0.0f); CHECK(r.clkFactor[2] == doctest::Approx(0.72f));   // refresh 1: clock 1 ticks
    const float held[4] = { r.clkFactor[0], r.clkFactor[1], r.clkFactor[2], r.clkFactor[3] };
    CHECK_FALSE(FaldPanelClockStep(&r, at(24.0), freq, 0.72f, -1, P));                // 24 ms = refresh 1 again: k = 0
    CHECK(r.clkElapsed == 0ull); CHECK(r.clkIndex == 1ull); CHECK_FALSE(r.clkSeeded);
    CHECK(r.clkFactor[0] == held[0]); CHECK(r.clkFactor[2] == held[2]);               // the previous run's words stand
    CHECK_FALSE(FaldPanelClockStep(&r, at(66.0), freq, 0.72f, -1, P));                // refresh 4: k = 3 (2, 3, 4)
    CHECK(r.clkElapsed == 3ull); CHECK(r.clkIndex == 4ull);
    CHECK(r.clkFactor[0] == doctest::Approx(0.9216f)); CHECK(r.clkFactor[1] == doctest::Approx(0.72f));   // clock 0: 2, 4 | 2
    CHECK(r.clkFactor[2] == doctest::Approx(0.72f)); CHECK(r.clkFactor[3] == doctest::Approx(0.72f));     // clock 1: 3 | 3
    CHECK(r.clkTimeMs == doctest::Approx(66.0));
    // a long static pause is NOT a reset: k > 64, factors exactly 1, the index keeps counting from the same origin,
    // and lock acquisition restarts immediately on the pause run itself (gain == 1, clkLockRuns == 0).
    CHECK_FALSE(FaldPanelClockStep(&r, at(66.0 + 5000.0), freq, 0.72f, -1, P));
    CHECK(r.clkElapsed == 300ull); CHECK(r.clkIndex == 304ull); CHECK(r.stateValid);
    CHECK(r.clkGain == doctest::Approx(1.0)); CHECK(r.clkLockRuns == 0u);
    CHECK(r.clkFactor[0] == 1.0f); CHECK(r.clkFactor[1] == 1.0f); CHECK(r.clkFactor[2] == 1.0f); CHECK(r.clkFactor[3] == 1.0f);
    // resets = a new origin and index 0: closure, parity, refresh period, a layer-idle period
    CHECK(FaldPanelClockStep(&r, at(6000.0), freq, 0.60f, -1, P));
    CHECK(r.clkOriginQpc == at(6000.0)); CHECK(r.clkIndex == 0ull); CHECK(r.clkClosure == 0.60f);
    CHECK_FALSE(FaldPanelClockStep(&r, at(6017.0), freq, 0.60f, -1, P));
    CHECK(FaldPanelClockStep(&r, at(6034.0), freq, 0.60f, 1, P));
    CHECK(r.clkOriginQpc == at(6034.0)); CHECK(r.clkW[0] == 0.0f); CHECK(r.clkW[1] == 1.0f);
    CHECK_FALSE(FaldPanelClockStep(&r, at(6051.0), freq, 0.60f, 1, P));
    CHECK(FaldPanelClockStep(&r, at(6068.0), freq, 0.60f, 1, 20.8542f));              // 60 -> 47.952 Hz
    CHECK(r.clkOriginQpc == at(6068.0)); CHECK(r.clkRefreshMs == 20.8542f);
    CHECK_FALSE(FaldPanelClockStep(&r, at(6068.0 + 21.0), freq, 0.60f, 1, 20.8542f));
    MonitorContext ctx;
    ctx.fald = &r;
    FaldLayerIdle(&ctx);                                         // the layer did not run for a frame
    ctx.fald = nullptr;
    CHECK(FaldPanelClockStep(&r, at(7000.0), freq, 0.60f, 1, 20.8542f));
    CHECK(r.clkOriginQpc == at(7000.0)); CHECK(r.clkIndex == 0ull);
    // out-of-range settings are clamped before they are compared: no reset storm from a NaN / 7 in the INI
    CHECK_FALSE(FaldPanelClockStep(&r, at(7021.0), freq, 0.60f, 1, 20.8542f));
    CHECK(FaldPanelClockStep(&r, at(7042.0), freq, 9.0f, 7, 20.8542f));              // -> closure 1, parity unknown: a change
    CHECK_FALSE(FaldPanelClockStep(&r, at(7063.0), freq, 9.0f, 7, 20.8542f));        // ... but the same values again are not
    CHECK(r.clkClosure == 1.0f); CHECK(r.clkParity == -1);
}

TEST_CASE("FALD panel clock: settle hold, setting clamps, INI parity text") {
    // settle hold in ELAPSED REFRESHES: 2 ceil(ln 0.0005 / ln(1 - closure)) + 2, capped at 120 (dlc/fald/paneltime.py
    // settle_refreshes)
    CHECK(FaldPanelClockSettleFrames(0.72f) == 14u);
    CHECK(FaldPanelClockSettleFrames(0.5f) == 24u);
    CHECK(FaldPanelClockSettleFrames(1.0f) == 4u);
    CHECK(FaldPanelClockSettleFrames(0.05f) == FALD_CLOCK_SETTLE_MAX);   // 300 uncapped: a low closure cannot re-render for seconds
    CHECK(FaldPanelClockSettleFrames(-3.0f) == FALD_CLOCK_SETTLE_MAX);   // clamped
    CHECK(FALD_CLOCK_SETTLE_MAX == 120u);
    // INI parity: only "-1" / "0" / "1" are a parity; empty / garbage must NOT read as 0 (a known parity)
    CHECK(FaldPanelClockParityFromText(L"-1") == -1); CHECK(FaldPanelClockParityFromText(L"0") == 0);
    CHECK(FaldPanelClockParityFromText(L"1") == 1); CHECK(FaldPanelClockParityFromText(L" 1 ") == 1);
    CHECK(FaldPanelClockParityFromText(L"") == -1); CHECK(FaldPanelClockParityFromText(L"abc") == -1);
    CHECK(FaldPanelClockParityFromText(L"1x") == -1); CHECK(FaldPanelClockParityFromText(L"2") == -1);
    CHECK(FaldPanelClockParityFromText(L"0.5") == -1); CHECK(FaldPanelClockParityFromText(nullptr) == -1);
    // settings: closure 0.05..1 (NaN -> 0.72), parity -1 / 0 / 1
    CHECK(FaldPanelClockClosure(0.72f) == 0.72f);
    CHECK(FaldPanelClockClosure(0.0f) == FALD_CLOCK_CLOSURE_MIN);
    CHECK(FaldPanelClockClosure(2.0f) == FALD_CLOCK_CLOSURE_MAX);
    CHECK(FaldPanelClockClosure(std::nanf("")) == FALD_CLOCK_CLOSURE_DEFAULT);
    CHECK(FaldPanelClockParity(-1) == -1); CHECK(FaldPanelClockParity(0) == 0); CHECK(FaldPanelClockParity(1) == 1);
    CHECK(FaldPanelClockParity(2) == -1); CHECK(FaldPanelClockParity(-7) == -1);
    // -2 (the removed plain-mean A/B arm) is no parity any more: unknown, from the pipe's clamp and from an INI alike
    CHECK(FaldPanelClockParity(-2) == -1);
    CHECK(FaldPanelClockParityFromText(L"-2") == -1);
    // LED lag's modes: 3 = the panel clock; 0, the removed first-order 1 / 2 and anything else = off
    CHECK(FaldTemporalModeOf(3u) == FALD_TEMPORAL_PANEL);
    for (unsigned int m : { 0u, 1u, 2u, 4u, 7u, 0xFFFFFFFFu }) CHECK(FaldTemporalModeOf(m) == FALD_TEMPORAL_OFF);
    FaldSettings d;
    CHECK(d.temporalMode == 0u);                               // experimental: default OFF
    CHECK(d.clockClosure == FALD_CLOCK_CLOSURE_DEFAULT); CHECK(d.clockParity == -1);
    // the panel clock's settle hold and its layer-idle reset
    MonitorContext ctx;
    FaldResources* r = new FaldResources();
    ctx.fald = r;
    r->valid = true; r->temporalMode = FALD_TEMPORAL_PANEL; r->settleLeft = 5; r->stateValid = true;
    CHECK(FaldSettlePending(&ctx));
    FaldLayerIdle(&ctx);                                       // a layer-off period voids the clocks
    CHECK_FALSE(r->stateValid);
    CHECK_FALSE(FaldSettlePending(&ctx));
    CHECK(r->lastRunQpc == 0);                                 // ... and the next run has no interval: it re-seeds
    ctx.fald = nullptr;
    delete r;
}

// FLD3: the 40 FLD2 words + 8 (word 40 transfer, 41 sdr_gamma, 42-47 reserved); tables follow at byte 192.
// Words 32-35 all zero = no pedestal colour (an SDR fit without one still needs the transfer words).
static Image Fld3Image(uint32_t transfer, float gamma) {
    Image im = Image::Valid();
    im.header[0] = 0x464C4433u;                                  // 'FLD3'
    im.header.resize(48, 0);
    im.header[40] = transfer;
    im.SetF(41, gamma);
    return im;
}

TEST_CASE("FALD loader: FLD1/FLD2 files are PQ (HDR) fits; FLD3 carries the signal transfer") {
    FaldPanelParams p; std::string err;
    {
        FaldTempFile tf(L"test_fald_fld1_transfer.bin");
        WriteBytes(tf.path, Image::Valid().Bytes());
        REQUIRE(LoadFaldPanelParams(tf.path, p, err));
        CHECK(p.transfer == FALD_TRANSFER_PQ);
        CHECK_FALSE(p.hasTransfer);
        CHECK(p.sdrGamma == doctest::Approx(0.0f));
    }
    {
        // an SDR (ACM) fit: gamma codes, the panel's own power law 2.27 (the PA32UCXR 2026-09-14 value)
        FaldTempFile tf(L"test_fald_fld3_gamma.bin");
        WriteBytes(tf.path, Fld3Image(1u, 2.2709f).Bytes());
        FaldPanelParams q;
        REQUIRE(LoadFaldPanelParams(tf.path, q, err));
        CHECK(q.hasTransfer);
        CHECK(q.transfer == FALD_TRANSFER_GAMMA);
        CHECK(q.sdrGamma == doctest::Approx(2.2709f));
        CHECK_FALSE(q.hasPedColour);                                // words 32-35 zero: white pedestal, as FLD1
        CHECK(q.pedRGB[0] == doctest::Approx(1.0f)); CHECK(q.pedRGB[2] == doctest::Approx(1.0f));
        CHECK(q.white == doctest::Approx(1842.0f));
        CHECK(q.curve.size() == 16); CHECK(q.kEst[5] == doctest::Approx(0.10f));   // tables read from the 192-byte offset
        CHECK(q.kTrue.size() == 36);
    }
    {
        // FLD3 with transfer 0 is a PQ fit that happens to use the long header (word 41 ignored)
        FaldTempFile tf(L"test_fald_fld3_pq.bin");
        WriteBytes(tf.path, Fld3Image(0u, 9.0f).Bytes());
        FaldPanelParams q;
        REQUIRE(LoadFaldPanelParams(tf.path, q, err));
        CHECK(q.hasTransfer);
        CHECK(q.transfer == FALD_TRANSFER_PQ);
        CHECK(q.sdrGamma == doctest::Approx(0.0f));
    }
    {
        // FLD3 with a pedestal colour block: both features at once
        FaldTempFile tf(L"test_fald_fld3_colour.bin");
        Image im = Fld3Image(1u, 2.2f);
        im.SetF(32, 0.756f); im.SetF(33, 1.057f); im.SetF(34, 1.366f); im.header[35] = 1u;
        WriteBytes(tf.path, im.Bytes());
        FaldPanelParams q;
        REQUIRE(LoadFaldPanelParams(tf.path, q, err));
        CHECK(q.hasPedColour);
        CHECK(q.pedRGB[2] == doctest::Approx(1.366f));
        CHECK(q.transfer == FALD_TRANSFER_GAMMA);
        CHECK(q.sdrGamma == doctest::Approx(2.2f));
    }
}

TEST_CASE("FALD loader: implausible FLD3 transfer words are refused, not defaulted") {
    FaldPanelParams p; std::string err;
    {
        FaldTempFile tf(L"test_fald_fld3_badxfer.bin");
        WriteBytes(tf.path, Fld3Image(2u, 2.2f).Bytes());          // unknown transfer code
        CHECK_FALSE(LoadFaldPanelParams(tf.path, p, err));
        CHECK(err.find("transfer") != std::string::npos);
    }
    {
        FaldTempFile tf(L"test_fald_fld3_gamma_lo.bin");
        WriteBytes(tf.path, Fld3Image(1u, 0.5f).Bytes());          // gamma below 1
        CHECK_FALSE(LoadFaldPanelParams(tf.path, p, err));
        CHECK(err.find("sdr_gamma") != std::string::npos);
    }
    {
        FaldTempFile tf(L"test_fald_fld3_gamma_hi.bin");
        WriteBytes(tf.path, Fld3Image(1u, 5.0f).Bytes());          // gamma above 4
        CHECK_FALSE(LoadFaldPanelParams(tf.path, p, err));
        CHECK(err.find("sdr_gamma") != std::string::npos);
    }
    {
        FaldTempFile tf(L"test_fald_fld3_gamma_zero.bin");
        WriteBytes(tf.path, Fld3Image(1u, 0.0f).Bytes());          // gamma word missing on a gamma fit
        CHECK_FALSE(LoadFaldPanelParams(tf.path, p, err));
        CHECK(err.find("sdr_gamma") != std::string::npos);
    }
    {
        // FLD3 magic but the file ends before the 192-byte header: refused as short, not parsed from table bytes
        FaldTempFile tf(L"test_fald_fld3_short.bin");
        std::vector<char> b = Fld3Image(1u, 2.2f).Bytes();
        b.resize(180);
        WriteBytes(tf.path, b);
        CHECK_FALSE(LoadFaldPanelParams(tf.path, p, err));
        CHECK(err.find("too short") != std::string::npos);
    }
    {
        // full FLD3 header, one float missing from the tables
        FaldTempFile tf(L"test_fald_fld3_size.bin");
        Image im = Fld3Image(1u, 2.2f);
        im.kTrue.pop_back();
        WriteBytes(tf.path, im.Bytes());
        CHECK_FALSE(LoadFaldPanelParams(tf.path, p, err));
        CHECK(err.find("size mismatch") != std::string::npos);
    }
}

TEST_CASE("FALD loader: nothing of a previously loaded file survives the next load") {
    // Build loads into long-lived resources (FaldResources::params): an SDR (FLD3, gamma, coloured pedestal)
    // file followed by an HDR FLD1 file must come back as a plain PQ file with loader defaults.
    FaldTempFile tf3(L"test_fald_reset_fld3.bin");
    Image im3 = Fld3Image(1u, 2.4f);
    im3.SetF(29, 1.0f); im3.SetF(30, 8.0f);
    im3.SetF(32, 0.756f); im3.SetF(33, 1.057f); im3.SetF(34, 1.366f); im3.header[35] = 1u;
    WriteBytes(tf3.path, im3.Bytes());
    FaldTempFile tf1(L"test_fald_reset_fld1.bin");
    WriteBytes(tf1.path, Image::Valid().Bytes());

    FaldPanelParams p; std::string err;
    REQUIRE(LoadFaldPanelParams(tf3.path, p, err));
    REQUIRE(p.transfer == FALD_TRANSFER_GAMMA);
    REQUIRE(p.hasPedColour);
    REQUIRE(LoadFaldPanelParams(tf1.path, p, err));
    CHECK(p.transfer == FALD_TRANSFER_PQ);
    CHECK_FALSE(p.hasTransfer);
    CHECK(p.sdrGamma == doctest::Approx(0.0f));
    CHECK_FALSE(p.hasPedColour);
    CHECK(p.pedRGB[2] == doctest::Approx(1.0f));
    CHECK(p.lumFadeLo == doctest::Approx(0.5f)); CHECK(p.lumFadeHi == doctest::Approx(5.0f));
    // a failed load leaves defaults too, not the old file
    REQUIRE(LoadFaldPanelParams(tf3.path, p, err));
    CHECK_FALSE(LoadFaldPanelParams(L"test_fald_reset_missing.bin", p, err));
    CHECK(p.transfer == FALD_TRANSFER_PQ);
    CHECK(p.curve.empty());
}

TEST_CASE("FALD refused-file state: keeps the overlay asleep only while nothing changed") {
    MonitorContext ctx;
    ctx.width = 3840; ctx.height = 2160; ctx.isHDREnabled = false;
    FaldSettings s; s.enabled = true; s.paramsPath = L"C:\\panels\\hdr_fit.bin"; s.reloadSeq = 3;
    CHECK_FALSE(FaldLayerRefused(&ctx, s));                  // no resources yet: let the render thread try
    FaldResources* r = new FaldResources();
    ctx.fald = r;
    r->paramsPath = s.paramsPath; r->reloadSeq = 3; r->builtForHdr = false; r->width = 3840; r->height = 2160;
    r->valid = false; r->lastError = "panel file transfer is PQ (HDR fit) but the monitor is in SDR (ACM)";
    CHECK_FALSE(FaldLayerRefused(&ctx, s));                  // failed, but not on the file (e.g. a resource failure)
    r->refusedByFile = true;
    CHECK(FaldLayerRefused(&ctx, s));
    FaldSettings s2 = s; s2.reloadSeq = 4;
    CHECK_FALSE(FaldLayerRefused(&ctx, s2));                 // set_fald_params / GUI browse: retry
    s2 = s; s2.paramsPath = L"C:\\panels\\sdr_fit.bin";
    CHECK_FALSE(FaldLayerRefused(&ctx, s2));                 // another file: retry
    ctx.isHDREnabled = true;
    CHECK_FALSE(FaldLayerRefused(&ctx, s));                  // mode switch: the same file may now be right
    ctx.isHDREnabled = false; ctx.width = 2560;
    CHECK_FALSE(FaldLayerRefused(&ctx, s));                  // resize
    ctx.width = 3840; r->valid = true;
    CHECK_FALSE(FaldLayerRefused(&ctx, s));
    ctx.fald = nullptr;
    delete r;
}

TEST_CASE("FALD panel file transfer peek + mode match") {
    uint32_t t = 99;
    FaldTempFile tf1(L"test_fald_peek_xfer1.bin");
    WriteBytes(tf1.path, Image::Valid().Bytes());
    CHECK(FaldPanelFileTransfer(tf1.path, t)); CHECK(t == FALD_TRANSFER_PQ);
    FaldTempFile tf2(L"test_fald_peek_xfer2.bin");
    Image im2 = Image::Valid(); im2.header[0] = 0x464C4432u; im2.header.resize(40, 0);
    im2.SetF(32, 1.0f); im2.SetF(33, 1.0f); im2.SetF(34, 1.0f);
    WriteBytes(tf2.path, im2.Bytes());
    t = 99; CHECK(FaldPanelFileTransfer(tf2.path, t)); CHECK(t == FALD_TRANSFER_PQ);
    FaldTempFile tf3(L"test_fald_peek_xfer3.bin");
    WriteBytes(tf3.path, Fld3Image(1u, 2.2f).Bytes());
    t = 99; CHECK(FaldPanelFileTransfer(tf3.path, t)); CHECK(t == FALD_TRANSFER_GAMMA);
    CHECK(FaldPanelFileHasPedColour(tf3.path) == false);            // FLD3 without a colour block
    FaldTempFile tf3c(L"test_fald_peek_xfer3c.bin");
    Image im3c = Fld3Image(1u, 2.2f);
    im3c.SetF(32, 1.0f); im3c.SetF(33, 1.0f); im3c.SetF(34, 1.0f);
    WriteBytes(tf3c.path, im3c.Bytes());
    CHECK(FaldPanelFileHasPedColour(tf3c.path));                   // FLD3 with a colour block
    FaldTempFile tf4(L"test_fald_peek_xfer4.bin");
    Image im4 = Image::Valid(); im4.header[0] = 0x31444C46u;        // not a panel file
    WriteBytes(tf4.path, im4.Bytes());
    t = 99; CHECK_FALSE(FaldPanelFileTransfer(tf4.path, t)); CHECK(t == 99u);   // left untouched
    CHECK_FALSE(FaldPanelFileTransfer(L"test_fald_peek_xfer_missing.bin", t));

    CHECK(FaldTransferMatchesMode(FALD_TRANSFER_PQ, true));
    CHECK_FALSE(FaldTransferMatchesMode(FALD_TRANSFER_PQ, false));
    CHECK(FaldTransferMatchesMode(FALD_TRANSFER_GAMMA, false));
    CHECK_FALSE(FaldTransferMatchesMode(FALD_TRANSFER_GAMMA, true));
}

// FLD4: the 48 FLD3 words + 56 (word 48 step count, 49-52 activation rule lit_nits / lit_frac / dim_nits / dim_frac,
// 53-55 reserved, 56-103 = 24 x (zone fraction lo, boost)); tables follow at byte 416. Written for every fit with a
// black-frame LED boost LUT (DLC export.py); words 32-39 / 40-41 as in FLD3.
static Image Fld4Image(const std::vector<std::pair<float, float>>& steps, uint32_t transfer = 0u, float gamma = 0.0f) {
    Image im = Image::Valid();
    im.header[0] = 0x464C4434u;                                  // 'FLD4'
    im.header.resize(104, 0);
    im.header[40] = transfer;
    im.SetF(41, gamma);
    im.header[48] = (uint32_t)steps.size();
    im.SetF(49, 0.35f); im.SetF(50, 0.0f); im.SetF(51, 0.011f); im.SetF(52, 0.19f);
    for (size_t i = 0; i < steps.size() && i < 24; i++) { im.SetF(56 + 2 * (int)i, steps[i].first); im.SetF(57 + 2 * (int)i, steps[i].second); }
    return im;
}

// The measured PA32UCXR staircase (DLC results/fald_inside_2026-09-18/boost_table.json, 15 steps of 2304 zones).
static const std::vector<std::pair<float, float>> kBoostSteps = {
    { 0.0f, 1.1783925f }, { 38.0f / 2304.0f, 1.1666131f }, { 145.5f / 2304.0f, 1.1458136f }, { 166.5f / 2304.0f, 1.1140031f },
    { 192.0f / 2304.0f, 1.1027556f }, { 213.5f / 2304.0f, 1.0962563f }, { 234.5f / 2304.0f, 1.0f }, { 255.5f / 2304.0f, 1.0712100f },
    { 276.0f / 2304.0f, 1.0631246f }, { 312.0f / 2304.0f, 1.0573641f }, { 330.0f / 2304.0f, 1.0487917f }, { 414.0f / 2304.0f, 1.0270433f },
    { 486.0f / 2304.0f, 1.0166089f }, { 654.0f / 2304.0f, 1.0080826f }, { 801.0f / 2304.0f, 1.0f } };

TEST_CASE("FALD loader: FLD4 carries the black-frame LED boost LUT; older files load without one") {
    FaldPanelParams p; std::string err;
    {
        FaldTempFile tf(L"test_fald_fld4_valid.bin");
        WriteBytes(tf.path, Fld4Image(kBoostSteps).Bytes());
        REQUIRE(LoadFaldPanelParams(tf.path, p, err));
        CHECK(p.hasBoost);
        CHECK(p.boostN == 15u);
        CHECK(p.boostLo[0] == 0.0f); CHECK(p.boostVal[0] == doctest::Approx(1.1783925f));
        CHECK(p.boostLo[6] == doctest::Approx(234.5f / 2304.0f)); CHECK(p.boostVal[6] == 1.0f);
        CHECK(p.boostLo[14] == doctest::Approx(801.0f / 2304.0f)); CHECK(p.boostVal[14] == 1.0f);
        CHECK(p.boostVal[15] == 0.0f);                              // unused entries stay zero
        CHECK(p.boostLitNits == doctest::Approx(0.35f)); CHECK(p.boostLitFrac == 0.0f);
        CHECK(p.boostDimNits == doctest::Approx(0.011f)); CHECK(p.boostDimFrac == doctest::Approx(0.19f));
        CHECK(p.hasTransfer); CHECK(p.transfer == FALD_TRANSFER_PQ); CHECK_FALSE(p.hasPedColour);
        CHECK(p.white == doctest::Approx(1842.0f));
        CHECK(p.curve.size() == 16); CHECK(p.kTrue.size() == 36);
        CHECK(p.curve[15] == doctest::Approx(1.0f)); CHECK(p.kEst[5] == doctest::Approx(0.10f));   // tables read from the 416-byte offset
    }
    {
        // the maximum of 24 steps; with a pedestal colour block and a gamma transfer: every optional block at once
        FaldTempFile tf(L"test_fald_fld4_full.bin");
        std::vector<std::pair<float, float>> steps;
        for (int i = 0; i < 24; i++) steps.push_back({ (float)i / 24.0f, 1.2f - 0.008f * (float)i });
        Image im = Fld4Image(steps, 1u, 2.2f);
        im.SetF(32, 0.756f); im.SetF(33, 1.057f); im.SetF(34, 1.366f); im.header[35] = 1u;
        WriteBytes(tf.path, im.Bytes());
        FaldPanelParams q;
        REQUIRE(LoadFaldPanelParams(tf.path, q, err));
        CHECK(q.boostN == 24u); CHECK(q.boostLo[23] == doctest::Approx(23.0f / 24.0f));
        CHECK(q.hasPedColour); CHECK(q.transfer == FALD_TRANSFER_GAMMA); CHECK(q.sdrGamma == doctest::Approx(2.2f));
    }
    {
        // step count 0 = no boost: the block is ignored, the defaults stay
        FaldTempFile tf(L"test_fald_fld4_empty.bin");
        Image im = Fld4Image({});
        im.SetF(49, -5.0f);                                          // garbage in an unused block is not read
        WriteBytes(tf.path, im.Bytes());
        FaldPanelParams q;
        REQUIRE(LoadFaldPanelParams(tf.path, q, err));
        CHECK_FALSE(q.hasBoost); CHECK(q.boostN == 0u);
        CHECK(q.boostLitNits == doctest::Approx(0.35f));
        CHECK(FaldBoostOfCount(q, 100u) == 1.0f);
    }
    {
        // FLD1 / FLD2 / FLD3 files: boost absent
        FaldTempFile tf1(L"test_fald_fld4_old1.bin");
        WriteBytes(tf1.path, Image::Valid().Bytes());
        FaldPanelParams q;
        REQUIRE(LoadFaldPanelParams(tf1.path, q, err));
        CHECK_FALSE(q.hasBoost); CHECK(q.boostN == 0u);
        FaldTempFile tf2(L"test_fald_fld4_old2.bin");
        Image im2 = Image::Valid(); im2.header[0] = 0x464C4432u; im2.header.resize(40, 0);
        im2.SetF(32, 1.0f); im2.SetF(33, 1.0f); im2.SetF(34, 1.0f);
        WriteBytes(tf2.path, im2.Bytes());
        REQUIRE(LoadFaldPanelParams(tf2.path, q, err));
        CHECK_FALSE(q.hasBoost); CHECK(q.boostN == 0u);
        FaldTempFile tf3(L"test_fald_fld4_old3.bin");
        Image im3 = Fld3Image(1u, 2.2f);
        im3.header[42] = 7u;                                         // FLD3 reserved words are not a boost block
        WriteBytes(tf3.path, im3.Bytes());
        REQUIRE(LoadFaldPanelParams(tf3.path, q, err));
        CHECK_FALSE(q.hasBoost); CHECK(q.boostN == 0u);
    }
    {
        // reset-on-load: an FLD4 file followed by an FLD1 file leaves no boost behind
        FaldTempFile tf4(L"test_fald_fld4_reset4.bin");
        WriteBytes(tf4.path, Fld4Image(kBoostSteps).Bytes());
        FaldTempFile tf1(L"test_fald_fld4_reset1.bin");
        WriteBytes(tf1.path, Image::Valid().Bytes());
        FaldPanelParams q;
        REQUIRE(LoadFaldPanelParams(tf4.path, q, err));
        REQUIRE(q.hasBoost);
        REQUIRE(LoadFaldPanelParams(tf1.path, q, err));
        CHECK_FALSE(q.hasBoost); CHECK(q.boostN == 0u); CHECK(q.boostVal[0] == 0.0f);
        CHECK(FaldBoostOfCount(q, 10u) == 1.0f);
    }
}

TEST_CASE("FALD loader: implausible FLD4 boost words are refused, not defaulted") {
    FaldPanelParams p; std::string err;
    auto refused = [&](const wchar_t* name, const Image& im, const char* needle) {
        FaldTempFile tf(name);
        WriteBytes(tf.path, im.Bytes());
        err.clear();
        CHECK_FALSE(LoadFaldPanelParams(tf.path, p, err));
        CHECK_MESSAGE(err.find(needle) != std::string::npos, err);
    };
    { Image im = Fld4Image(kBoostSteps); im.header[48] = 25u; refused(L"test_fald_fld4_count.bin", im, "boost step count"); }
    { Image im = Fld4Image({ { 0.0f, 1.17f }, { 0.2f, 1.1f }, { 0.1f, 1.0f } }); refused(L"test_fald_fld4_desc.bin", im, "boost LUT"); }
    { Image im = Fld4Image({ { 0.0f, 1.17f }, { 0.2f, 1.1f }, { 0.2f, 1.0f } }); refused(L"test_fald_fld4_equal.bin", im, "boost LUT"); }
    { Image im = Fld4Image({ { 0.0f, 1.17f }, { 1.5f, 1.0f } }); refused(L"test_fald_fld4_lo_hi.bin", im, "boost LUT"); }
    { Image im = Fld4Image({ { -0.1f, 1.17f }, { 0.5f, 1.0f } }); refused(L"test_fald_fld4_lo_neg.bin", im, "boost LUT"); }
    // the step range is FALD_BOOST_STEP_MIN..MAX = 0.25..4 since 2026-10-19 (0.5..2 before: 0.4 / 2.5 now load)
    { Image im = Fld4Image({ { 0.0f, 0.2f } }); refused(L"test_fald_fld4_val_lo.bin", im, "boost LUT"); }
    { Image im = Fld4Image({ { 0.0f, 0.2499f } }); refused(L"test_fald_fld4_val_lo2.bin", im, "boost LUT"); }
    { Image im = Fld4Image({ { 0.0f, 4.001f } }); refused(L"test_fald_fld4_val_hi.bin", im, "boost LUT"); }
    { Image im = Fld4Image({ { 0.0f, -1.0f } }); refused(L"test_fald_fld4_val_neg.bin", im, "boost LUT"); }
    { Image im = Fld4Image({ { 0.0f, 1.17f } }); im.header[57] = 0x7FC00000u; refused(L"test_fald_fld4_nan.bin", im, "boost LUT"); }
    { Image im = Fld4Image({ { 0.0f, 1.17f } }); im.header[57] = 0u; refused(L"test_fald_fld4_zero.bin", im, "boost LUT"); }   // a missing boost is not 1.0
    { Image im = Fld4Image(kBoostSteps); im.SetF(49, -1.0f); refused(L"test_fald_fld4_lit.bin", im, "boost activation"); }
    { Image im = Fld4Image(kBoostSteps); im.SetF(50, 1.0f); refused(L"test_fald_fld4_litfrac.bin", im, "boost activation"); }
    { Image im = Fld4Image(kBoostSteps); im.SetF(52, 1.5f); refused(L"test_fald_fld4_dimfrac.bin", im, "boost activation"); }
    { Image im = Fld4Image(kBoostSteps); im.header[51] = 0x7FC00000u; refused(L"test_fald_fld4_dimnan.bin", im, "boost activation"); }
    { Image im = Fld4Image(kBoostSteps, 2u); refused(L"test_fald_fld4_xfer.bin", im, "transfer"); }
    { Image im = Fld4Image(kBoostSteps); im.kEst.pop_back(); refused(L"test_fald_fld4_size.bin", im, "size mismatch"); }
    {
        // FLD4 magic but the file ends inside the 416-byte header: refused as short, not parsed from table bytes
        FaldTempFile tf(L"test_fald_fld4_short.bin");
        std::vector<char> b = Fld4Image(kBoostSteps).Bytes();
        b.resize(400);
        WriteBytes(tf.path, b);
        CHECK_FALSE(LoadFaldPanelParams(tf.path, p, err));
        CHECK(err.find("too short") != std::string::npos);
    }
    {
        // an FLD3-sized file with the FLD4 magic (header + tables of an FLD3): short or size mismatch, never loaded
        FaldTempFile tf(L"test_fald_fld4_as3.bin");
        Image im = Fld3Image(0u, 0.0f); im.header[0] = 0x464C4434u;
        WriteBytes(tf.path, im.Bytes());
        CHECK_FALSE(LoadFaldPanelParams(tf.path, p, err));
    }
}

TEST_CASE("FALD loader: FLD4 word 53 selects the zone rule; a legacy file (word 53 = 0) loads as LIT-or-DIM") {
    FaldPanelParams p; std::string err;
    {
        // legacy: words 53-55 zero (what every exporter before C12b wrote)
        FaldTempFile tf(L"test_fald_rule_legacy.bin");
        WriteBytes(tf.path, Fld4Image(kBoostSteps).Bytes());
        REQUIRE(LoadFaldPanelParams(tf.path, p, err));
        CHECK(p.hasBoost); CHECK(p.boostRule == FALD_BOOST_RULE_DIM);
        CHECK(p.boostMeanGamma == 0.62f); CHECK(p.boostMeanThresh == 0.0693f);      // the defaults, unused
        CHECK(p.boostDimNits == doctest::Approx(0.011f)); CHECK(p.boostDimFrac == doctest::Approx(0.19f));
    }
    {
        // rule 0: words 54 / 55 are not read (garbage there neither refuses the file nor lands in the parameters)
        FaldTempFile tf(L"test_fald_rule_legacy_garbage.bin");
        Image im = Fld4Image(kBoostSteps); im.SetF(54, -7.0f); im.header[55] = 0x7FC00000u;
        WriteBytes(tf.path, im.Bytes());
        REQUIRE(LoadFaldPanelParams(tf.path, p, err));
        CHECK(p.boostRule == FALD_BOOST_RULE_DIM); CHECK(p.boostMeanGamma == 0.62f); CHECK(p.boostMeanThresh == 0.0693f);
    }
    {
        FaldTempFile tf(L"test_fald_rule_mean.bin");
        Image im = Fld4Image(kBoostSteps); im.header[53] = 1u; im.SetF(54, 0.62f); im.SetF(55, 0.0693f);
        WriteBytes(tf.path, im.Bytes());
        REQUIRE(LoadFaldPanelParams(tf.path, p, err));
        CHECK(p.hasBoost); CHECK(p.boostN == 15u); CHECK(p.boostRule == FALD_BOOST_RULE_MEAN);
        CHECK(p.boostMeanGamma == 0.62f); CHECK(p.boostMeanThresh == 0.0693f);
        CHECK(p.boostLitNits == doctest::Approx(0.35f)); CHECK(p.boostLitFrac == 0.0f);   // LIT is common to both rules
        CHECK(p.boostLo[6] == doctest::Approx(234.5f / 2304.0f));                         // the LUT still reads from word 56
        // the gate's edges: gamma 4 is in, other values travel as written
        im.SetF(54, 4.0f); im.SetF(55, 12.5f);
        WriteBytes(tf.path, im.Bytes());
        REQUIRE(LoadFaldPanelParams(tf.path, p, err));
        CHECK(p.boostMeanGamma == 4.0f); CHECK(p.boostMeanThresh == 12.5f);
    }
    {
        // step count 0: the whole block is ignored, rule word included
        FaldTempFile tf(L"test_fald_rule_empty.bin");
        Image im = Fld4Image({}); im.header[53] = 9u;
        WriteBytes(tf.path, im.Bytes());
        REQUIRE(LoadFaldPanelParams(tf.path, p, err));
        CHECK_FALSE(p.hasBoost); CHECK(p.boostRule == FALD_BOOST_RULE_DIM);
    }
    {
        // reset-on-load: a mean-rule file followed by a legacy one leaves no rule behind
        FaldTempFile tfm(L"test_fald_rule_reset_mean.bin");
        Image im = Fld4Image(kBoostSteps); im.header[53] = 1u; im.SetF(54, 0.5f); im.SetF(55, 0.09f);
        WriteBytes(tfm.path, im.Bytes());
        FaldTempFile tfl(L"test_fald_rule_reset_legacy.bin");
        WriteBytes(tfl.path, Fld4Image(kBoostSteps).Bytes());
        FaldPanelParams q;
        REQUIRE(LoadFaldPanelParams(tfm.path, q, err));
        REQUIRE(q.boostRule == FALD_BOOST_RULE_MEAN); CHECK(q.boostMeanGamma == 0.5f);
        REQUIRE(LoadFaldPanelParams(tfl.path, q, err));
        CHECK(q.boostRule == FALD_BOOST_RULE_DIM); CHECK(q.boostMeanGamma == 0.62f); CHECK(q.boostMeanThresh == 0.0693f);
    }
    auto refused = [&](const wchar_t* name, const Image& im, const char* needle) {
        FaldTempFile tf(name);
        WriteBytes(tf.path, im.Bytes());
        err.clear();
        CHECK_FALSE(LoadFaldPanelParams(tf.path, p, err));
        CHECK_MESSAGE(err.find(needle) != std::string::npos, err);
    };
    auto meanImage = [](float gamma, float thresh) {
        Image im = Fld4Image(kBoostSteps); im.header[53] = 1u; im.SetF(54, gamma); im.SetF(55, thresh); return im;
    };
    { Image im = Fld4Image(kBoostSteps); im.header[53] = 2u; refused(L"test_fald_rule_kind2.bin", im, "zone rule"); }
    { Image im = Fld4Image(kBoostSteps); im.SetF(53, 1.0f); refused(L"test_fald_rule_kind_float.bin", im, "zone rule"); }   // a FLOAT 1 is not kind 1
    refused(L"test_fald_rule_g0.bin", meanImage(0.0f, 0.0693f), "mean-rule");
    refused(L"test_fald_rule_gneg.bin", meanImage(-0.62f, 0.0693f), "mean-rule");
    refused(L"test_fald_rule_ghi.bin", meanImage(4.5f, 0.0693f), "mean-rule");
    refused(L"test_fald_rule_t0.bin", meanImage(0.62f, 0.0f), "mean-rule");                    // also: kind 1 with words 54 / 55 left zero
    refused(L"test_fald_rule_tneg.bin", meanImage(0.62f, -0.1f), "mean-rule");
    { Image im = meanImage(0.62f, 0.0693f); im.header[54] = 0x7FC00000u; refused(L"test_fald_rule_gnan.bin", im, "mean-rule"); }
    { Image im = meanImage(0.62f, 0.0693f); im.header[55] = 0x7FC00000u; refused(L"test_fald_rule_tnan.bin", im, "mean-rule"); }
    { Image im = meanImage(0.62f, 0.0693f); im.header[55] = 0x7F800000u; refused(L"test_fald_rule_tinf.bin", im, "mean-rule"); }
}

// One 80 x 45-px zone, black but a w x h rect of `nits` at its top-left corner (the layout of the refit's observations).
static std::vector<float> ZoneWithRect(int w, int h, float nits, float bg = 0.0f) {
    std::vector<float> z(80 * 45, bg);
    for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) z[(size_t)y * 80 + x] = nits;
    return z;
}

TEST_CASE("FALD boost zone rule: CPU reference follows the 2026-09-20 observations (LIT-or-MEAN) and the legacy rule") {
    FaldPanelParams dimRule;                                       // defaults = the legacy rule's shipped numbers
    FaldPanelParams meanRule; meanRule.boostRule = FALD_BOOST_RULE_MEAN;
    REQUIRE(dimRule.boostRule == FALD_BOOST_RULE_DIM);
    auto act = [](const FaldPanelParams& p, const std::vector<float>& z) { return FaldBoostZoneActive(p, z.data(), z.size()); };
    // PQ10 code -> nits of the probes: 16 -> 0.0054, 32 -> 0.0216, 37 -> 0.0300, 85 -> 0.2003, 99 -> 0.298, 111 -> 0.403
    // LIT (both rules): one 10-nit pixel, a 2-px column at 0.4 nits; not at 0.3 nits
    CHECK(act(meanRule, ZoneWithRect(1, 1, 10.0f)));    CHECK(act(dimRule, ZoneWithRect(1, 1, 10.0f)));
    CHECK(act(meanRule, ZoneWithRect(2, 45, 0.403f)));  CHECK(act(dimRule, ZoneWithRect(2, 45, 0.403f)));
    CHECK_FALSE(act(meanRule, ZoneWithRect(2, 45, 0.298f))); CHECK_FALSE(act(dimRule, ZoneWithRect(2, 45, 0.298f)));
    // the 0.2-nit slivers that pin the threshold: 14 px no, 16 px yes (both rules agree here)
    CHECK_FALSE(act(meanRule, ZoneWithRect(14, 45, 0.2003f))); CHECK(act(meanRule, ZoneWithRect(16, 45, 0.2003f)));
    CHECK_FALSE(act(dimRule, ZoneWithRect(14, 45, 0.2003f)));  CHECK(act(dimRule, ZoneWithRect(16, 45, 0.2003f)));
    // full fields: code 16 black, code 32 not
    CHECK_FALSE(act(meanRule, ZoneWithRect(80, 45, 0.0054f))); CHECK(act(meanRule, ZoneWithRect(80, 45, 0.0216f)));
    // the camera's seeds (2026-09-20) — where the rules DIFFER: a solid 57x32 block at code 37 and a 40x23 one at
    // 0.017 / 0.03 / 0.1 nits do NOT count (the legacy pixel-fraction rule counts all four)
    CHECK_FALSE(act(meanRule, ZoneWithRect(57, 32, 0.0300f))); CHECK(act(dimRule, ZoneWithRect(57, 32, 0.0300f)));
    CHECK_FALSE(act(meanRule, ZoneWithRect(40, 23, 0.0170f))); CHECK(act(dimRule, ZoneWithRect(40, 23, 0.0170f)));
    CHECK_FALSE(act(meanRule, ZoneWithRect(40, 23, 0.0300f))); CHECK(act(dimRule, ZoneWithRect(40, 23, 0.0300f)));
    CHECK_FALSE(act(meanRule, ZoneWithRect(40, 23, 0.1000f))); CHECK(act(dimRule, ZoneWithRect(40, 23, 0.1000f)));
    CHECK(act(meanRule, ZoneWithRect(80, 45, 0.0300f)));           // ... while the full zone at code 37 does
    // the mean is of nits^gamma against thresh, with the file's parameters
    FaldPanelParams q = meanRule; q.boostMeanGamma = 1.0f; q.boostMeanThresh = 0.05f;
    CHECK(act(q, ZoneWithRect(80, 45, 0.0501f))); CHECK_FALSE(act(q, ZoneWithRect(80, 45, 0.0499f)));
    CHECK(act(q, ZoneWithRect(41, 45, 0.1f)));    CHECK_FALSE(act(q, ZoneWithRect(39, 45, 0.1f)));
    // zeros, negatives and NaN contribute nothing (no pow(0) / log of a negative), an empty zone is black
    std::vector<float> bad(80 * 45, 0.0f); bad[0] = -5.0f; bad[1] = std::nanf(""); bad[2] = 0.0f;
    CHECK_FALSE(act(meanRule, bad)); CHECK_FALSE(act(dimRule, bad));
    CHECK_FALSE(FaldBoostZoneActive(meanRule, nullptr, 0)); CHECK_FALSE(FaldBoostZoneActive(meanRule, bad.data(), 0));
}

TEST_CASE("FALD boost lookup by zone count follows DLC FaldModel.boost_of_fraction") {
    // the step applies from the first N with N / zones >= lo; an edge that IS a zone count (38 / 2304 went through
    // float32) stays at that count. DLC twin: panelfile.boost_zone_threshold (tests/test_fald_boost_gpu.py).
    CHECK(FaldBoostZoneThreshold(0.0f, 2304u) == 0u);
    CHECK(FaldBoostZoneThreshold(38.0f / 2304.0f, 2304u) == 38u);
    CHECK(FaldBoostZoneThreshold(145.5f / 2304.0f, 2304u) == 146u);
    CHECK(FaldBoostZoneThreshold(234.5f / 2304.0f, 2304u) == 235u);
    CHECK(FaldBoostZoneThreshold(255.5f / 2304.0f, 2304u) == 256u);
    CHECK(FaldBoostZoneThreshold(801.0f / 2304.0f, 2304u) == 801u);
    CHECK(FaldBoostZoneThreshold(1.0f, 2304u) == 2304u);
    for (unsigned int n = 0; n <= 2304u; n++)                       // every exact edge of this lattice round-trips float32
        CHECK(FaldBoostZoneThreshold((float)((double)n / 2304.0), 2304u) == n);
    CHECK(FaldBoostZoneThreshold(0.5f, 512u * 512u) == 131072u);    // the loader's largest lattice

    FaldTempFile tf(L"test_fald_fld4_lookup.bin");
    Image im = Fld4Image(kBoostSteps);
    im.header[1] = 48u; im.header[2] = 48u;                          // the PA32UCXR lattice (the lookup needs cols x rows)
    WriteBytes(tf.path, im.Bytes());
    FaldPanelParams p; std::string err;
    REQUIRE(LoadFaldPanelParams(tf.path, p, err));
    CHECK(FaldBoostOfCount(p, 0u) == doctest::Approx(1.1783925f));
    CHECK(FaldBoostOfCount(p, 37u) == doctest::Approx(1.1783925f));
    CHECK(FaldBoostOfCount(p, 38u) == doctest::Approx(1.1666131f));
    CHECK(FaldBoostOfCount(p, 126u) == doctest::Approx(1.1666131f));  // the 600-px window on black (HW 2026-09-18)
    CHECK(FaldBoostOfCount(p, 145u) == doctest::Approx(1.1666131f));
    CHECK(FaldBoostOfCount(p, 146u) == doctest::Approx(1.1458136f));
    CHECK(FaldBoostOfCount(p, 234u) == doctest::Approx(1.0962563f));
    CHECK(FaldBoostOfCount(p, 235u) == 1.0f);                         // the dead band N 235..255
    CHECK(FaldBoostOfCount(p, 255u) == 1.0f);
    CHECK(FaldBoostOfCount(p, 256u) == doctest::Approx(1.0712100f));
    CHECK(FaldBoostOfCount(p, 800u) == doctest::Approx(1.0080826f));
    CHECK(FaldBoostOfCount(p, 801u) == 1.0f);
    CHECK(FaldBoostOfCount(p, 2304u) == 1.0f);
    // a LUT that starts above 0: below its first step the boost is 1
    FaldTempFile tf2(L"test_fald_fld4_lookup2.bin");
    Image im2 = Fld4Image({ { 0.25f, 1.1f } });
    WriteBytes(tf2.path, im2.Bytes());                               // 2 x 2 lattice: the step starts at 1 zone of 4
    REQUIRE(LoadFaldPanelParams(tf2.path, p, err));
    CHECK(FaldBoostOfCount(p, 0u) == 1.0f);
    CHECK(FaldBoostOfCount(p, 1u) == doctest::Approx(1.1f));
}

TEST_CASE("FALD boost LUT: steps below 0.5 (small-highlight SUPPRESSION) load and look up like the CPU reference") {
    // The 27-inch 1152-zone class dims isolated highlights: a 1 % window reaches 0.35-0.6 x the mid-APL level (zoo research
    // 2026-10-19 §3). A fitted LUT therefore steps BELOW 1 at small non-black zone counts; the loader takes 0.25..4 since
    // 2026-10-19 (the shader multiplies B_true by the step and divides by max(B_true, 1e-9) — any positive step is safe).
    // 48 x 24 = 1152 zones: x0.35 up to 11 non-black zones (1 %), x0.6 up to 115 (10 %), x1 above 50 %, the edges 0.25 / 4.
    const double edges[6] = { 0.0, 12.0 / 1152.0, 116.0 / 1152.0, 0.5, 0.9, 0.95 };   // the fit's zone fractions (float64)
    const float steps[6] = { 0.35f, 0.6f, 0.8f, 1.0f, 0.25f, 4.0f };
    std::vector<std::pair<float, float>> suppress;
    for (int i = 0; i < 6; i++) suppress.push_back({ (float)edges[i], steps[i] });                    // the file: float32
    FaldTempFile tf(L"test_fald_fld4_suppress.bin");
    Image im = Fld4Image(suppress);
    im.header[1] = 48u; im.header[2] = 24u;                           // the lookup needs cols x rows
    WriteBytes(tf.path, im.Bytes());
    FaldPanelParams p; std::string err;
    REQUIRE_MESSAGE(LoadFaldPanelParams(tf.path, p, err), err);
    REQUIRE(p.hasBoost); REQUIRE(p.boostN == 6u);
    CHECK(p.boostVal[0] == 0.35f); CHECK(p.boostVal[4] == 0.25f); CHECK(p.boostVal[5] == 4.0f);
    CHECK(FaldPanelFileHasBoost(tf.path));
    // the CPU reference of HLSL pass 1a = the model's boost_of_fraction on the fit's float64 edges (the last step with
    // lo <= N / zones, 1 below the first): every zone count of the lattice
    size_t bad = 0;
    for (unsigned int n = 0; n <= 1152u; n++) {
        const double frac = (double)n / 1152.0;
        float want = 1.0f;
        for (int i = 0; i < 6; i++) if (frac >= edges[i]) want = steps[i];
        if (FaldBoostOfCount(p, n) != want) bad++;
    }
    CHECK(bad == 0);
    CHECK(FaldBoostOfCount(p, 0u) == 0.35f);   CHECK(FaldBoostOfCount(p, 11u) == 0.35f);   // a 1 % highlight: x0.35
    CHECK(FaldBoostOfCount(p, 12u) == 0.6f);   CHECK(FaldBoostOfCount(p, 115u) == 0.6f);
    CHECK(FaldBoostOfCount(p, 576u) == 1.0f);  CHECK(FaldBoostOfCount(p, 1037u) == 0.25f);
    CHECK(FaldBoostOfCount(p, 1095u) == 4.0f); CHECK(FaldBoostOfCount(p, 1152u) == 4.0f);
}

TEST_CASE("FALD panel file peeks understand FLD4") {
    FaldTempFile tf(L"test_fald_peek_fld4.bin");
    WriteBytes(tf.path, Fld4Image(kBoostSteps).Bytes());
    uint32_t t = 99;
    CHECK(FaldPanelFileHasBoost(tf.path));
    CHECK(FaldPanelFileTransfer(tf.path, t)); CHECK(t == FALD_TRANSFER_PQ);
    CHECK_FALSE(FaldPanelFileHasPedColour(tf.path));
    FaldTempFile tfg(L"test_fald_peek_fld4g.bin");
    Image img = Fld4Image(kBoostSteps, 1u, 2.2f);
    img.SetF(32, 1.0f); img.SetF(33, 1.0f); img.SetF(34, 1.0f);
    WriteBytes(tfg.path, img.Bytes());
    t = 99; CHECK(FaldPanelFileTransfer(tfg.path, t)); CHECK(t == FALD_TRANSFER_GAMMA);
    CHECK(FaldPanelFileHasPedColour(tfg.path));
    FaldTempFile tf0(L"test_fald_peek_fld4_0.bin");
    WriteBytes(tf0.path, Fld4Image({}).Bytes());
    CHECK_FALSE(FaldPanelFileHasBoost(tf0.path));                   // FLD4 with step count 0
    FaldTempFile tf3(L"test_fald_peek_fld4_3.bin");
    Image im3 = Fld3Image(0u, 0.0f);
    WriteBytes(tf3.path, im3.Bytes());
    CHECK_FALSE(FaldPanelFileHasBoost(tf3.path));                   // FLD3
    FaldTempFile tf1(L"test_fald_peek_fld4_1.bin");
    WriteBytes(tf1.path, Image::Valid().Bytes());
    CHECK_FALSE(FaldPanelFileHasBoost(tf1.path));                   // FLD1 (its curve words are not a boost block)
    CHECK_FALSE(FaldPanelFileHasBoost(L"test_fald_peek_fld4_missing.bin"));
}

// ---------------------------------------------------------------------------------------------------------------------
// FLD5 (work guide P10, the CONTEXT zone statistic "ctxpow"): the FLD4 layout + words 42-46 (42 = statKind 1, 43 m0,
// 44 g_lit, 45 floor, 46 eps; 47 reserved zero). DLC export.stat_ctx_words / panelfile.read_panel_file are the twins.
// ---------------------------------------------------------------------------------------------------------------------
static Image Fld5Image(const std::vector<std::pair<float, float>>& steps, uint32_t transfer = 0u, float gamma = 0.0f,
                       float m0 = 1.9645f, float gLit = 0.0556f, float floorFrac = 0.1539f, float eps = 0.05f) {
    Image im = Fld4Image(steps, transfer, gamma);
    im.header[0] = 0x464C4435u;                                  // 'FLD5'
    im.header[42] = 1u;                                          // FALD_STAT_CTXPOW
    im.SetF(43, m0); im.SetF(44, gLit); im.SetF(45, floorFrac); im.SetF(46, eps);
    im.header[47] = 0u;
    return im;
}

TEST_CASE("FALD loader: FLD5 carries the P10 context statistic (PQ / gamma, with and without a boost LUT)") {
    CHECK(FALD_MAGIC5 == 0x464C4435u);
    CHECK(FALD_STAT_AREA == 0u); CHECK(FALD_STAT_CTXPOW == 1u);
    {   // the defaults: every older file is the area law
        FaldPanelParams d;
        CHECK(d.statKind == FALD_STAT_AREA); CHECK(d.ctxEps == 0.05f);
    }
    struct V { uint32_t transfer; float gamma; bool boost; const char* what; };
    const V vs[] = { { 0u, 0.0f, false, "PQ, no boost" }, { 0u, 0.0f, true, "PQ + boost" },
                     { 1u, 2.2f, false, "gamma, no boost" }, { 1u, 2.2f, true, "gamma + boost" } };
    for (const V& v : vs) {
        CAPTURE(v.what);
        FaldTempFile tf(L"test_fald_fld5_valid.bin");
        WriteBytes(tf.path, Fld5Image(v.boost ? kBoostSteps : std::vector<std::pair<float, float>>{}, v.transfer, v.gamma,
                                      2.5f, 0.1f, 0.2f, 0.04f).Bytes());
        FaldPanelParams p; std::string err;
        REQUIRE_MESSAGE(LoadFaldPanelParams(tf.path, p, err), err);
        CHECK(p.statKind == FALD_STAT_CTXPOW);
        CHECK(p.ctxM0 == 2.5f); CHECK(p.ctxGLit == 0.1f); CHECK(p.ctxFloor == 0.2f); CHECK(p.ctxEps == 0.04f);
        CHECK(p.hasTransfer); CHECK(p.transfer == v.transfer);
        if (v.transfer == 1u) CHECK(p.sdrGamma == 2.2f);
        CHECK(p.hasBoost == v.boost);
        CHECK(p.boostN == (v.boost ? (uint32_t)kBoostSteps.size() : 0u));
        CHECK(p.curve.size() == 16); CHECK(p.kTrue.size() == 36); CHECK(p.kEst.size() == 36);
        // the cheap header peeks
        uint32_t t = 99;
        CHECK(FaldPanelFileTransfer(tf.path, t)); CHECK(t == v.transfer);
        CHECK(FaldPanelFileHasBoost(tf.path) == v.boost);
        CHECK_FALSE(FaldPanelFileHasPedColour(tf.path));
    }
    {   // the parse from memory (the hook's live delivery) gives the same params
        const std::vector<char> b = Fld5Image(kBoostSteps).Bytes();
        FaldPanelParams p; std::string err;
        REQUIRE_MESSAGE(ParseFaldPanelParams(b.data(), b.size(), p, err), err);
        CHECK(p.statKind == FALD_STAT_CTXPOW); CHECK(p.ctxM0 == 1.9645f); CHECK(p.ctxEps == 0.05f);
    }
    {   // an FLD4 file never reads words 42-47 (reserved there): garbage in them is the area law
        Image im = Fld4Image(kBoostSteps);
        im.header[42] = 1u; im.SetF(43, 7.0f); im.SetF(46, 1e-9f); im.header[47] = 5u;
        FaldTempFile tf(L"test_fald_fld4_w42.bin");
        WriteBytes(tf.path, im.Bytes());
        FaldPanelParams p; std::string err;
        REQUIRE_MESSAGE(LoadFaldPanelParams(tf.path, p, err), err);
        CHECK(p.statKind == FALD_STAT_AREA); CHECK(p.ctxM0 == 0.0f); CHECK(p.ctxEps == 0.05f);
    }
    {   // reset on load: an FLD5 file followed by an FLD4 one leaves no context statistic behind
        FaldTempFile t5(L"test_fald_fld5_reset5.bin"), t4(L"test_fald_fld5_reset4.bin");
        WriteBytes(t5.path, Fld5Image({}).Bytes());
        WriteBytes(t4.path, Fld4Image({}).Bytes());
        FaldPanelParams p; std::string err;
        REQUIRE(LoadFaldPanelParams(t5.path, p, err)); CHECK(p.statKind == FALD_STAT_CTXPOW);
        REQUIRE(LoadFaldPanelParams(t4.path, p, err)); CHECK(p.statKind == FALD_STAT_AREA); CHECK(p.ctxFloor == 0.0f);
    }
    {   // the bounds themselves load (eps exactly 1e-4 and 10, g_lit / floor exactly 0 and 1)
        for (const auto& w : { std::array<float, 4>{ 1e-3f, 0.0f, 0.0f, 1e-4f }, std::array<float, 4>{ 1e4f, 1.0f, 1.0f, 10.0f } }) {
            FaldTempFile tf(L"test_fald_fld5_bounds.bin");
            WriteBytes(tf.path, Fld5Image({}, 0u, 0.0f, w[0], w[1], w[2], w[3]).Bytes());
            FaldPanelParams p; std::string err;
            CHECK_MESSAGE(LoadFaldPanelParams(tf.path, p, err), err);
        }
    }
}

TEST_CASE("FALD loader: implausible FLD5 zone-statistic words are refused, not defaulted") {
    const float nan = std::nanf(""), inf = INFINITY;
    struct Bad { int word; bool isUint; uint32_t u; float f; const char* why; };
    const Bad bads[] = {
        { 42, true, 0u, 0.0f, "unknown zone statistic" },            // FLD5 exists only for the context statistic
        { 42, true, 2u, 0.0f, "unknown zone statistic" },
        { 43, false, 0, 0.0f, "implausible context-statistic words" },   // m0 > 0
        { 43, false, 0, -1.0f, "implausible context-statistic words" },
        { 43, false, 0, nan, "implausible context-statistic words" },
        { 43, false, 0, inf, "implausible context-statistic words" },
        { 44, false, 0, -0.01f, "implausible context-statistic words" },   // g_lit in 0..1
        { 44, false, 0, 1.5f, "implausible context-statistic words" },
        { 44, false, 0, nan, "implausible context-statistic words" },
        { 45, false, 0, -0.1f, "implausible context-statistic words" },    // floor in 0..1
        { 45, false, 0, 1.01f, "implausible context-statistic words" },
        { 45, false, 0, nan, "implausible context-statistic words" },
        { 46, false, 0, 5e-5f, "implausible context-statistic words" },    // eps in [1e-4, 10] (a denormal: ln 0 on a GPU)
        { 46, false, 0, 0.0f, "implausible context-statistic words" },
        { 46, false, 0, 10.5f, "implausible context-statistic words" },
        { 46, false, 0, nan, "implausible context-statistic words" },
        { 47, true, 1u, 0.0f, "implausible context-statistic words" },     // reserved zero
    };
    for (const Bad& b : bads) {
        CAPTURE(b.word); CAPTURE(b.u); CAPTURE(b.f);
        for (bool boost : { false, true }) {
            Image im = Fld5Image(boost ? kBoostSteps : std::vector<std::pair<float, float>>{});
            if (b.isUint) im.header[b.word] = b.u; else im.SetF(b.word, b.f);
            FaldTempFile tf(L"test_fald_fld5_bad.bin");
            WriteBytes(tf.path, im.Bytes());
            FaldPanelParams p; std::string err;
            CHECK_FALSE(LoadFaldPanelParams(tf.path, p, err));
            CHECK(err.find(b.why) == 0);
            CHECK(p.statKind == FALD_STAT_AREA);                     // nothing of a refused file survives
        }
    }
    {   // FLD5 keeps every FLD4 refusal: a bad boost block or transfer word is refused as before
        Image im = Fld5Image(kBoostSteps);
        im.header[48] = 25u;
        FaldTempFile tf(L"test_fald_fld5_badboost.bin");
        WriteBytes(tf.path, im.Bytes());
        FaldPanelParams p; std::string err;
        CHECK_FALSE(LoadFaldPanelParams(tf.path, p, err));
        CHECK(err == "implausible boost step count");
        Image im2 = Fld5Image({}, 2u);
        WriteBytes(tf.path, im2.Bytes());
        CHECK_FALSE(LoadFaldPanelParams(tf.path, p, err));
        CHECK(err.find("unknown transfer") == 0);
    }
    {   // truncated to the FLD3 header: too short for FLD5's 416 bytes
        std::vector<char> b = Fld5Image({}).Bytes();
        b.resize(200);
        FaldTempFile tf(L"test_fald_fld5_short.bin");
        WriteBytes(tf.path, b);
        FaldPanelParams p; std::string err;
        CHECK_FALSE(LoadFaldPanelParams(tf.path, p, err));
    }
}

// ---------------------------------------------------------------------------------------------------------------------
// WARP: the P10 statistic in the statistic pass (FaldCtxDrive), one-slice and two-slice zones, against a CPU reference
// of DLC gpuemu Emu._zone_drive_from_sums. The layer's correction is made the identity (gain clamp 1..1, tmin 0) so the
// round-1 drives the layer leaves in driveTex are the source frame's zone drives. Compiled from the current source (not
// the shipped bytecode). The same file as FLD4 (words 42-47 zero) must give the area law: the statKind gate.
// ---------------------------------------------------------------------------------------------------------------------
namespace {

struct CtxPanel {
    uint32_t cols, rows, cellW, cellH;
    bool fld5 = true;
};
const float kCtxWhite = 1000.0f, kCtxFloorNits = 0.5f, kCtxArea0 = 1150.0f;
const float kCtxM0 = 1.9645f, kCtxGLit = 0.0556f, kCtxFloorFrac = 0.1539f, kCtxEps = 0.05f;
const uint32_t kCtxCurveN = 256;

float CtxCurveValue(uint32_t i) {
    const float lnMin = std::log(1e-2f), lnMax = std::log(10000.0f);
    const float ln = lnMin + (lnMax - lnMin) * (float)i / (float)(kCtxCurveN - 1);
    float d = (ln - std::log(0.3f)) / (std::log(kCtxWhite) - std::log(0.3f));
    d = d < 0.0f ? 0.0f : (d > 1.0f ? 1.0f : d);
    return std::pow(d, 1.3f);
}

std::vector<char> MakeCtxPanel(const CtxPanel& s) {
    const uint32_t sub = 2, reach = 1, W = 2 * reach + 1;
    std::vector<uint32_t> h(104, 0);
    auto U = [&](size_t i, uint32_t v) { h[i] = v; };
    auto F = [&](size_t i, float v) { std::memcpy(&h[i], &v, 4); };
    U(0, s.fld5 ? 0x464C4435u : 0x464C4434u);
    U(1, s.cols); U(2, s.rows); U(3, sub); U(4, s.cellW); U(5, s.cellH);
    U(8, reach); U(9, reach); U(10, reach); U(11, reach); U(12, kCtxCurveN);
    F(13, kCtxWhite); F(14, 0.0f); F(15, kCtxArea0);                    // tmin 0: no pedestal term
    F(16, 0.2627f); F(17, 0.678f); F(18, 0.0593f);
    F(19, 1.0f); F(20, 1.0f); F(21, kCtxFloorNits);                     // gain clamp 1..1: the correction is the identity
    F(22, std::log(1e-2f)); F(23, std::log(10000.0f));
    U(40, 0u);                                                          // PQ
    if (s.fld5) { U(42, 1u); F(43, kCtxM0); F(44, kCtxGLit); F(45, kCtxFloorFrac); F(46, kCtxEps); }
    std::vector<float> t;
    for (uint32_t i = 0; i < kCtxCurveN; i++) t.push_back(CtxCurveValue(i));
    for (int k = 0; k < 2; k++) {                                       // k_true, k_est: a normalised bump
        std::vector<float> kk;
        double sum = 0.0;
        for (uint32_t so = 0; so < sub * sub; so++)
            for (uint32_t j = 0; j < W; j++)
                for (uint32_t i = 0; i < W; i++) {
                    const float v = (i == reach && j == reach) ? 1.0f : 0.25f;
                    kk.push_back(v); sum += v;
                }
        for (float v : kk) t.push_back((float)(v / (sum / (sub * sub))));
    }
    std::vector<char> b(h.size() * 4 + t.size() * 4);
    std::memcpy(b.data(), h.data(), h.size() * 4);
    std::memcpy(b.data() + h.size() * 4, t.data(), t.size() * 4);
    return b;
}

// HLSL PanelNits for transfer 0, the brightest channel, capped at white: s of the statistic pass
double CtxS(float scrgb) {
    static const float M[3][3] = { { 0.6274040f, 0.3292820f, 0.0433136f }, { 0.0690970f, 0.9195400f, 0.0113612f },
                                   { 0.0163916f, 0.0880132f, 0.8955950f } };
    float mc = 0.0f;
    for (int c = 0; c < 3; c++) {
        const float n = std::max(M[c][0] * scrgb + M[c][1] * scrgb + M[c][2] * scrgb, 0.0f) * 80.0f;
        mc = std::max(mc, n);
    }
    return (double)std::min(mc, kCtxWhite);
}

double CtxDriveOf(double stat) {                                        // HLSL DriveOf on the panel's curve
    if (stat < (double)kCtxFloorNits) return 0.0;
    const double lnMin = std::log(1e-2f), lnMax = std::log(10000.0f);
    double u = (std::log(std::max(stat, 1e-3)) - lnMin) / (lnMax - lnMin);
    u = u < 0.0 ? 0.0 : (u > 1.0 ? 1.0 : u);
    const double x = u * (kCtxCurveN - 1);
    const uint32_t i0 = std::min((uint32_t)std::floor(x), kCtxCurveN - 1), i1 = std::min(i0 + 1, kCtxCurveN - 1);
    const double fr = x - (double)i0;
    return CtxCurveValue(i0) * (1.0 - fr) + CtxCurveValue(i1) * fr;
}

// one zone's drive: kind 0 = DriveOf(min(peak, total / A0)), kind 1 = gpuemu Emu._zone_drive_from_sums (ctxpow)
double CtxZoneDrive(const std::vector<double>& s, bool ctx) {
    double peak = 0.0, total = 0.0, lnSum = 0.0;
    for (double v : s) {
        if (v > kCtxFloorNits) { peak = std::max(peak, v); total += v; }
        lnSum += std::log(std::max(v, (double)kCtxEps));
    }
    if (!ctx) return CtxDriveOf(std::min(peak, total / kCtxArea0));
    const double m = std::exp(lnSum / (double)s.size());
    const double w = m / (kCtxM0 + m);
    const double gam = kCtxGLit + (1.0 - kCtxGLit) * (1.0 - w);
    const double frac = std::min(1.0, total / std::max((double)kCtxArea0 * peak, 1e-9));
    const double stat = peak > 0.0 ? peak * std::pow(frac, gam) : 0.0;
    const double fl = peak > 0.0 ? kCtxFloorFrac * (1.0 - w) * CtxDriveOf(peak) : 0.0;
    return std::max(CtxDriveOf(stat), fl);
}

bool RunCtxLayer(const std::wstring& panel, int width, int height, const std::vector<uint16_t>& frame,
                 std::vector<float>& drive, std::string& error) {
    MonitorContext ctx;
    ctx.width = width; ctx.height = height;
    ctx.isHDREnabled = true; ctx.isFP16SDR = false;
    ctx.swapchainFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
    FaldSettings& fs = ctx.hdrColorCorrection.fald;
    fs.enabled = true; fs.paramsPath = panel;
    fs.coreMode = FALD_CORE_MODE_C;                                    // the always-on core off
    if (!FaldEnsureResources(&ctx, fs)) {
        error = ctx.fald ? ctx.fald->lastError : std::string("no resources");
        FaldReleaseResources(&ctx);
        return false;
    }
    static const char* vsSrc = "struct O { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };"
                               "O main(uint id : SV_VertexID) { O o; o.uv = float2((id << 1) & 2, id & 2);"
                               "o.pos = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1); return o; }";
    ID3DBlob* vsBlob = nullptr;
    ID3D11VertexShader* vs = nullptr;
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = (UINT)width; td.Height = (UINT)height; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT; td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET;
    ID3D11Texture2D* target = nullptr; ID3D11RenderTargetView* rtv = nullptr;
    bool ok = SUCCEEDED(D3DCompile(vsSrc, strlen(vsSrc), "vs", nullptr, nullptr, "main", "vs_5_0", 0, 0, &vsBlob, nullptr)) &&
              SUCCEEDED(g_device->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &vs)) &&
              SUCCEEDED(g_device->CreateTexture2D(&td, nullptr, &target)) &&
              SUCCEEDED(g_device->CreateRenderTargetView(target, nullptr, &rtv));
    if (vsBlob) vsBlob->Release();
    if (ok) {
        D3D11_VIEWPORT vp = { 0, 0, (float)width, (float)height, 0, 1 };
        g_context->RSSetViewports(1, &vp);
        g_context->VSSetShader(vs, nullptr, 0);
        g_context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        g_context->UpdateSubresource(ctx.fald->inter, 0, nullptr, frame.data(), (UINT)width * 8u, 0);
        FaldRunPasses(&ctx, rtv, true);
        g_context->Flush();
        D3D11_TEXTURE2D_DESC dd;
        ctx.fald->driveTex->GetDesc(&dd);
        dd.Usage = D3D11_USAGE_STAGING; dd.BindFlags = 0; dd.CPUAccessFlags = D3D11_CPU_ACCESS_READ; dd.MiscFlags = 0;
        ID3D11Texture2D* st = nullptr;
        ok = SUCCEEDED(g_device->CreateTexture2D(&dd, nullptr, &st));
        if (ok) {
            g_context->CopyResource(st, ctx.fald->driveTex);
            D3D11_MAPPED_SUBRESOURCE m;
            ok = SUCCEEDED(g_context->Map(st, 0, D3D11_MAP_READ, 0, &m));
            if (ok) {
                drive.assign((size_t)dd.Width * dd.Height, 0.0f);
                for (UINT y = 0; y < dd.Height; y++)
                    std::memcpy(&drive[(size_t)y * dd.Width], (const uint8_t*)m.pData + (size_t)y * m.RowPitch, (size_t)dd.Width * 4);
                g_context->Unmap(st, 0);
            }
            st->Release();
        }
        if (!ok) error = "drive read-back";
    } else {
        error = "vertex shader / target";
    }
    if (rtv) rtv->Release();
    if (target) target->Release();
    if (vs) vs->Release();
    FaldReleaseResources(&ctx);
    return ok;
}

}  // namespace

TEST_CASE("FALD P10 ctxpow on WARP: the statistic pass gives the CPU reference's zone drives (one and two sweep slices)") {
    struct CtxWarpGuard {
        ID3D11Device* dev = nullptr;
        ID3D11DeviceContext* ic = nullptr;
        ID3D11Device* prevDev = g_device;
        ID3D11DeviceContext* prevIc = g_context;
        int savedHold = g_faldCoreHoldOverride;
        int savedPartial = g_faldPartialOverride;
        ~CtxWarpGuard() {
            ReleaseFaldShaders();
            g_faldCoreHoldOverride = savedHold;
            g_faldPartialOverride = savedPartial;
            g_context = prevIc;
            g_device = prevDev;
            if (ic) { ic->ClearState(); ic->Flush(); ic->Release(); }
            if (dev) dev->Release();
        }
    } guard;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    REQUIRE(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, &fl, 1, D3D11_SDK_VERSION, &guard.dev, nullptr, &guard.ic)));
    g_device = guard.dev; g_context = guard.ic;
    g_faldCoreHoldOverride = 0;                                        // every run a full one (WARP is far over the GPU budget)
    g_faldPartialOverride = 0;
    REQUIRE(InitFaldShadersFrom(FaldDefaultShaderSources()));          // the current source, not the shipped bytecode

    // scRGB values exact in half: 0, 5, 20, 100, 500, 1000 nits (x 1/80)
    const float kBlack = 0.0f, kField = 0.25f, kSpeck = 12.5f;
    const float palette[] = { 0.0f, 0.0625f, 0.25f, 1.25f, 6.25f };
    struct Lattice { CtxPanel s; const char* what; };
    const Lattice lattices[] = { { { 4, 3, 40, 30 }, "4x3 zones of 40x30 px (one sweep slice)" },
                                 { { 2, 2, 80, 64 }, "2x2 zones of 80x64 px (two sweep slices)" } };
    for (const Lattice& L : lattices) {
        CAPTURE(L.what);
        const int width = (int)(L.s.cols * L.s.cellW), height = (int)(L.s.rows * L.s.cellH);
        const UINT slices = FaldZoneSlices(L.s.cellW, L.s.cellH);
        CHECK(slices == (L.s.cellW * L.s.cellH > 4096u ? 2u : 1u));
        std::vector<float> img((size_t)width * height, 0.0f);          // grey scRGB per pixel
        uint32_t lcg = 777u;
        for (uint32_t cy = 0; cy < L.s.rows; cy++)
            for (uint32_t cx = 0; cx < L.s.cols; cx++) {
                const uint32_t z = cy * L.s.cols + cx;
                for (uint32_t ly = 0; ly < L.s.cellH; ly++)
                    for (uint32_t lx = 0; lx < L.s.cellW; lx++) {
                        float v;
                        if (z == 0) v = kBlack;                          // zone 0: black field ...
                        else if (z == 1 || z == 2) v = kField;           // zones 1, 2: a 20-nit field
                        else { lcg = lcg * 1664525u + 1013904223u; v = palette[(lcg >> 16) % 5u]; }   // the rest: mixed
                        img[(size_t)(cy * L.s.cellH + ly) * width + cx * L.s.cellW + lx] = v;
                    }
            }
        // ... a ONE-pixel 1000-nit speck on the black zone 0 and on the lit zone 1, in the zone's last rows (in the second
        // sweep slice when the zone has two: k = ly * zw + lx > 4096)
        const uint32_t sy = L.s.cellH - 3, sx = 5;
        img[(size_t)sy * width + sx] = kSpeck;
        img[(size_t)sy * width + L.s.cellW + sx] = kSpeck;
        std::vector<uint16_t> frame((size_t)width * height * 4);
        for (size_t i = 0; i < img.size(); i++) {
            const uint16_t hv = DirectX::PackedVector::XMConvertFloatToHalf(img[i]);
            frame[4 * i] = frame[4 * i + 1] = frame[4 * i + 2] = hv;
            frame[4 * i + 3] = 0x3C00;
        }
        // the CPU reference per zone, both statistics
        const size_t zones = (size_t)L.s.cols * L.s.rows;
        std::vector<double> refCtx(zones), refArea(zones);
        for (uint32_t cy = 0; cy < L.s.rows; cy++)
            for (uint32_t cx = 0; cx < L.s.cols; cx++) {
                std::vector<double> s;
                for (uint32_t ly = 0; ly < L.s.cellH; ly++)
                    for (uint32_t lx = 0; lx < L.s.cellW; lx++)
                        s.push_back(CtxS(img[(size_t)(cy * L.s.cellH + ly) * width + cx * L.s.cellW + lx]));
                refCtx[cy * L.s.cols + cx] = CtxZoneDrive(s, true);
                refArea[cy * L.s.cols + cx] = CtxZoneDrive(s, false);
            }
        // what P10 changes, on the reference itself: the black-field speck is FLOORED (floor (1 - w) DriveOf(peak) binds,
        // far above the area law's DriveOf(1000 / A0)); the lit-field speck UNLOCKS the zone toward its peak level; a
        // speck-free zone of a flat field is the same zone under both laws (frac = 1 at the field's own level)
        const double floorDrive = kCtxFloorFrac * CtxDriveOf(CtxS(kSpeck));
        CHECK(refCtx[0] > refArea[0] + 0.05);
        CHECK(refCtx[0] > 0.9 * floorDrive);
        CHECK(refCtx[1] > refArea[1] + 0.2);
        CHECK(refCtx[2] == doctest::Approx(refArea[2]).epsilon(1e-9));

        for (bool fld5 : { true, false }) {
            CAPTURE(fld5);
            CtxPanel spec = L.s; spec.fld5 = fld5;
            FaldTempFile tf(fld5 ? L"test_fald_ctx_warp5.bin" : L"test_fald_ctx_warp4.bin");
            WriteBytes(tf.path, MakeCtxPanel(spec));
            FaldPanelParams pp; std::string err;
            REQUIRE_MESSAGE(LoadFaldPanelParams(tf.path, pp, err), err);
            CHECK(pp.statKind == (fld5 ? FALD_STAT_CTXPOW : FALD_STAT_AREA));
            std::vector<float> drive;
            REQUIRE_MESSAGE(RunCtxLayer(tf.path, width, height, frame, drive, err), err);
            REQUIRE(drive.size() == zones);
            const std::vector<double>& ref = fld5 ? refCtx : refArea;
            for (size_t z = 0; z < zones; z++) {
                CAPTURE(z); CAPTURE(drive[z]); CAPTURE(ref[z]);
                CHECK(std::fabs((double)drive[z] - ref[z]) < 5e-4);
            }
        }
    }
}

// Cross-language check on a REAL export (no file in the repo: panel files are local data). Set FALD_TEST_PANEL_FILE
// to a file written by `python -m dlc.fald.export` and the C++ loader must accept it; FALD_TEST_PANEL_BOOST_STEPS
// (optional) = the boost step count it must carry. Without the variable the case checks nothing.
TEST_CASE("FALD loader: an exported panel file named by FALD_TEST_PANEL_FILE loads") {
    char* path = nullptr; size_t len = 0;
    if (_dupenv_s(&path, &len, "FALD_TEST_PANEL_FILE") != 0 || !path) return;
    std::string narrow(path); free(path);
    std::wstring wide(narrow.begin(), narrow.end());               // ASCII paths only (a test convenience)
    FaldPanelParams p; std::string err;
    const bool ok = LoadFaldPanelParams(wide, p, err);
    CHECK_MESSAGE(ok, err);
    if (!ok) return;
    MESSAGE("panel file: " << p.cols << "x" << p.rows << " cells, white " << p.white << ", boost steps " << p.boostN
            << ", lit " << p.boostLitNits << "/" << p.boostLitFrac << ", dim " << p.boostDimNits << "/" << p.boostDimFrac
            << ", boost(126 zones) " << FaldBoostOfCount(p, 126u) << ", boost(240 zones) " << FaldBoostOfCount(p, 240u)
            << ", boost(256 zones) " << FaldBoostOfCount(p, 256u));
    CHECK(FaldPanelFileHasBoost(wide) == p.hasBoost);
    char* steps = nullptr;
    if (_dupenv_s(&steps, &len, "FALD_TEST_PANEL_BOOST_STEPS") == 0 && steps) {
        CHECK(p.boostN == (uint32_t)std::atoi(steps));
        free(steps);
    }
}

// Opt-in GPU smoke of the temporal modes on the WARP software device (the only D3D in this file; work guide C13).
// FALD_TEST_WARP_DIR names a directory holding `panel.bin` (python -m dlc.fald.export, PQ transfer); FALD_TEST_WARP_MODE
// = the temporal mode (default 3; 0 = off), FALD_TEST_WARP_PARITY = the parity (default -1), FALD_TEST_WARP_PERIOD_US = the monitor's
// refresh period in microseconds (default 16667; a long one, e.g. 150000, makes runs share a refresh: k = 0). The case
// runs the layer on a dark
// frame, then six times on frames whose bright block moves and changes its level from run to run, and writes one fald_dump per run into <dir>/d0 .. d6 (the
// directories must exist; mode 3 waits > 64 refreshes once). DLC tests/test_fald_paneltime_warp.py (same variable) replays
// the dumps against the float64 reference law, the consumed backlight fields against the dumped maps, and the dumped k
// against the dumped run times (the phase-locked grid's DLC twin) — the runs are paced by this machine's clock, not by a
// display. Without the variable the case checks nothing. A `frame.rgba16f` next to
// panel.bin (frame-sized RGBA half) replaces both frames (C12b: the boost's zone rule on a device).
// FALD_TEST_WARP_STAR = 1 turns starfield balancing on at the FaldStarfieldSettings defaults, as CUSTOM. The dump reports the
// starfield settings and zone fields (DLC tests/test_fald_zone_slices_warp.py runs it on a sliced lattice).
TEST_CASE("FALD temporal modes on WARP: dumps for the DLC GPU-order twin (FALD_TEST_WARP_DIR)") {
    char* envDir = nullptr; size_t len = 0;
    if (_dupenv_s(&envDir, &len, "FALD_TEST_WARP_DIR") != 0 || !envDir) return;
    std::string narrow(envDir); free(envDir);
    std::wstring dir(narrow.begin(), narrow.end());                // ASCII paths only (a test convenience)
    auto envInt = [](const char* name, int dflt) {
        char* v = nullptr; size_t n = 0;
        if (_dupenv_s(&v, &n, name) != 0 || !v) return dflt;
        int out = std::atoi(v); free(v); return out;
    };
    const int mode = (int)FaldTemporalModeOf((unsigned int)envInt("FALD_TEST_WARP_MODE", 3)), parity = envInt("FALD_TEST_WARP_PARITY", -1);
    const float periodMs = (float)envInt("FALD_TEST_WARP_PERIOD_US", 16667) / 1000.0f;
    const bool star = envInt("FALD_TEST_WARP_STAR", 0) != 0;
    // the core governor (shared/fald_core_governor.h) caps full runs to its GPU budget: WARP is two orders over it, and a
    // held run advances no LED-lag bookkeeping — every run here is a full one (restored at the end)
    const int savedHold = g_faldCoreHoldOverride;
    g_faldCoreHoldOverride = 0;

    ID3D11Device* dev = nullptr; ID3D11DeviceContext* ic = nullptr;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, &fl, 1, D3D11_SDK_VERSION, &dev, nullptr, &ic);
    REQUIRE(SUCCEEDED(hr));
    g_device = dev; g_context = ic;
    REQUIRE(InitFaldShaders());

    FaldPanelParams pp; std::string err;
    REQUIRE_MESSAGE(LoadFaldPanelParams(dir + L"/panel.bin", pp, err), err);
    MonitorContext ctx;
    ctx.width = (int)(pp.originX + pp.latW); ctx.height = (int)(pp.originY + pp.latH);   // the lattice (any pitch) = the frame
    ctx.isHDREnabled = true;
    ctx.swapchainFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
    ctx.frameTimeExactMs = periodMs;
    FaldSettings& fs = ctx.hdrColorCorrection.fald;
    fs.enabled = true; fs.paramsPath = dir + L"/panel.bin";
    fs.coreMode = FALD_CORE_MODE_C;   // the always-on core off: this case holds the layer to its C reference
    fs.temporalMode = (unsigned int)mode; fs.clockParity = parity;
    fs.star.enabled = star; fs.star.autoTune = false;              // at its stored defaults, whatever the panel (CUSTOM)
    REQUIRE(FaldEnsureResources(&ctx, fs));

    // fullscreen triangle + an FP16 target standing in for the swapchain
    static const char* vsSrc = "struct O { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };"
                               "O main(uint id : SV_VertexID) { O o; o.uv = float2((id << 1) & 2, id & 2);"
                               "o.pos = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1); return o; }";
    ID3DBlob* vsBlob = nullptr;
    REQUIRE(SUCCEEDED(D3DCompile(vsSrc, strlen(vsSrc), "vs", nullptr, nullptr, "main", "vs_5_0", 0, 0, &vsBlob, nullptr)));
    ID3D11VertexShader* vs = nullptr;
    REQUIRE(SUCCEEDED(dev->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &vs)));
    vsBlob->Release();
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = (UINT)ctx.width; td.Height = (UINT)ctx.height; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT; td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET;
    ID3D11Texture2D* target = nullptr; ID3D11RenderTargetView* rtv = nullptr;
    REQUIRE(SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &target)));
    REQUIRE(SUCCEEDED(dev->CreateRenderTargetView(target, nullptr, &rtv)));

    // frames: 5-nit grey (scRGB 0.0625 = half 0x2C00), and the same with a 2x2-zone 1000-nit block (12.5 = 0x4A40)
    const uint16_t grey = 0x2C00, white = 0x4A40, one = 0x3C00;
    bool customFrame = false;
    std::vector<uint16_t> dark((size_t)ctx.width * ctx.height * 4), bright;
    for (size_t i = 0; i < dark.size(); i += 4) { dark[i] = dark[i + 1] = dark[i + 2] = grey; dark[i + 3] = one; }
    bright = dark;
    const UINT bx0 = pp.originX + (pp.cols / 2 - 1) * pp.cellW, by0 = pp.originY + (pp.rows / 2 - 1) * pp.cellH;
    for (UINT y = by0; y < by0 + 2 * pp.cellH; y++)
        for (UINT x = bx0; x < bx0 + 2 * pp.cellW; x++) {
            size_t o = ((size_t)y * ctx.width + x) * 4;
            bright[o] = bright[o + 1] = bright[o + 2] = white;
        }
    {   // optional <dir>/frame.rgba16f (width x height RGBA half, the fald_frame dump layout): replaces BOTH frames, so a
        // DLC test can put any content through the device — the zone-rule cases of the black-frame boost (work guide
        // C12b, DLC tests/test_fald_zone_rule_warp.py)
        std::ifstream ff(dir + L"/frame.rgba16f", std::ios::binary);
        if (ff) {
            ff.read((char*)dark.data(), (std::streamsize)(dark.size() * sizeof(uint16_t)));
            REQUIRE((size_t)ff.gcount() == dark.size() * sizeof(uint16_t));
            bright = dark;
            customFrame = true;
        }
    }
    D3D11_VIEWPORT vp = { 0, 0, (float)ctx.width, (float)ctx.height, 0, 1 };
    unsigned int expectSettle = 0;
    LARGE_INTEGER qf, qPrev = {};
    QueryPerformanceFrequency(&qf);
    for (int run = 0; run < 7; run++) {
        // every run a DIFFERENT frame (the block moves by a zone and changes its level: 1000 / 500 / 250 / 120 nits): a
        // k = 0 run then carries drives that differ from the frame it replaces, so "d_prev not updated on k = 0" and
        // "maps not rebound on k = 0" show in the dumps (a repeated static frame hides both)
        std::vector<uint16_t> moving;
        if (!customFrame && run > 0) {
            static const uint16_t levels[4] = { 0x4A40, 0x4640, 0x4240, 0x3E00 };   // 12.5, 6.25, 3.125, 1.5 (x 80 nits)
            moving = dark;
            const UINT mx0 = bx0 + (UINT)((run % 3) - 1 + 1) * pp.cellW - pp.cellW, my0 = by0 + (UINT)(run % 2) * pp.cellH;
            for (UINT y = my0; y < my0 + 2 * pp.cellH && y < (UINT)ctx.height; y++)
                for (UINT x = mx0; x < mx0 + 2 * pp.cellW && x < (UINT)ctx.width; x++) {
                    size_t o = ((size_t)y * ctx.width + x) * 4;
                    moving[o] = moving[o + 1] = moving[o + 2] = levels[run % 4];
                }
        }
        const std::vector<uint16_t>& frame = (run == 0) ? dark : (moving.empty() ? bright : moving);
        ic->UpdateSubresource(ctx.fald->inter, 0, nullptr, frame.data(), (UINT)ctx.width * 8u, 0);
        ic->RSSetViewports(1, &vp);
        ic->VSSetShader(vs, nullptr, 0);
        ic->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        {
            std::lock_guard<std::mutex> lk(g_monitorsMutex);
            ctx.faldDumpDir = dir + L"/d" + std::to_wstring(run);
        }
        ctx.faldDumpRequested.store(true);
        LARGE_INTEGER qNow;
        QueryPerformanceCounter(&qNow);
        // a run more than FALD_RESUME_GAP_MS after the previous one re-arms the hold (a resume): on WARP a run itself takes
        // longer than that since the 2026-10-22 passes, so it is measured here, not assumed; a gap within 30 ms of the
        // threshold is the layer's own clock's call (its QPC is taken inside the run) and is not checked
        const double gapMs = run == 0 ? 0.0 : (double)(qNow.QuadPart - qPrev.QuadPart) * 1000.0 / (double)qf.QuadPart;
        qPrev = qNow;
        FaldRunPasses(&ctx, rtv, run < 2);
        ic->Flush();
        CHECK_FALSE(ctx.faldDumpRequested.load());
        CHECK(ctx.fald->temporalMode == (unsigned int)mode);
        CHECK(ctx.fald->starOn == star);                           // the star textures exist exactly while the option is on
        CHECK((ctx.fald->starPlanTex != nullptr) == star);
        if (mode == (int)FALD_TEMPORAL_PANEL) {
            CHECK(ctx.fald->stateValid);
            if (run == 0) CHECK(ctx.fald->clkSeeded);             // run 0 seeds the clocks ...
            CHECK(ctx.fald->clkSeeded == (ctx.fald->clkIndex == 0ull));   // ... and only the seeding refresh re-seeds
            if (run < 2) CHECK(FaldSettlePending(&ctx));          // new content re-arms the hold; later runs pay it off by k:
            const unsigned int hold = FaldPanelClockSettleFrames(fs.clockClosure);   // per ELAPSED REFRESH, not per run
            const unsigned long long paid = ctx.fald->clkSeeded ? 0ull : ctx.fald->clkElapsed;
            const bool rearmed = run < 2 || gapMs > FALD_RESUME_GAP_MS;   // new content, or a resume (run 5: the long pause)
            expectSettle = rearmed ? hold : (paid < expectSettle ? expectSettle - (unsigned int)paid : 0u);
            if (std::fabs(gapMs - FALD_RESUME_GAP_MS) > 30.0) CHECK(ctx.fald->settleLeft == expectSettle);
            else expectSettle = ctx.fald->settleLeft;             // (the boundary case: carry the layer's own verdict on)
        }
        Sleep(run == 4 && mode == (int)FALD_TEMPORAL_PANEL ? 1150 : 12);   // one long static pause (k > 64 at 60 Hz): no reset
    }
    if (mode == (int)FALD_TEMPORAL_PANEL) {
        CHECK(ctx.fald->clkStateTex[0] != nullptr);
        fs.temporalMode = FALD_TEMPORAL_OFF;                       // leaving the mode releases its textures
        ctx.faldDumpRequested.store(false);
        FaldRunPasses(&ctx, rtv, true);
        CHECK(ctx.fald->clkStateTex[0] == nullptr); CHECK(ctx.fald->clkEstTex == nullptr);
        CHECK_FALSE(ctx.fald->stateValid);
    } else {
        CHECK(ctx.fald->clkStateTex[0] == nullptr);                // off never creates them
    }
    if (star) {                                                    // leaving the option releases its textures
        fs.star.enabled = false;
        ctx.faldDumpRequested.store(false);
        FaldRunPasses(&ctx, rtv, true);
        CHECK_FALSE(ctx.fald->starOn); CHECK(ctx.fald->starPlanTex == nullptr);
    }
    rtv->Release(); target->Release(); vs->Release();
    FaldReleaseResources(&ctx);
    ReleaseFaldShaders();
    g_context = nullptr; g_device = nullptr;
    ic->ClearState(); ic->Flush();
    ic->Release(); dev->Release();
    g_faldCoreHoldOverride = savedHold;
}

// Opt-in: the panel clock AT REST on WARP (shared/fald_temporal.h above FALD_CLOCK_REST_ALLOWED), dumped every run for the
// DLC float32 twin (tests/test_fald_paneltime_warp.py test_warp_rest_dumps_equal_the_twin, same variable). <dir> =
// FALD_TEST_WARP_REST_DIR holds `panel.bin` (python -m dlc.fald.export, PQ) and optionally `frame.rgba16f` (frame A; B =
// A with a 2 x 2-zone block raised); the case writes <dir>/on (the rule as shipped) and <dir>/off
// (g_faldClockRestOverride = 0) with one fald_dump per run in rNNN and `schedule.txt` ("run k newContent" per line). The
// time is SET (g_faldTestNowQpc), so k is the schedule's: a frame, long still stretches (newContent = false, k = 1: the
// settle re-runs of a still desktop), a content run with the same pixels, a content change and back, a k = 0 and a k = 2
// run. Without the variable the case checks nothing.
TEST_CASE("FALD panel clock at rest on WARP: dumps for the DLC twin (FALD_TEST_WARP_REST_DIR)") {
    char* envDir = nullptr; size_t len = 0;
    if (_dupenv_s(&envDir, &len, "FALD_TEST_WARP_REST_DIR") != 0 || !envDir) return;
    std::string narrow(envDir); free(envDir);
    const std::wstring dir(narrow.begin(), narrow.end());          // ASCII paths only (a test convenience)
    struct Restore { int hold; ~Restore() { g_faldClockRestOverride = -1; g_faldTestNowQpc = 0; g_faldCoreHoldOverride = hold; } } restore{ g_faldCoreHoldOverride };
    g_faldCoreHoldOverride = 0;                                    // every run a full one (WARP is far over the governor's budget)

    struct Step { int k; bool content; int frame; };               // frame 0 = A, 1 = B
    std::vector<Step> sched;
    sched.push_back({ 0, true, 0 });                               // the seed
    for (int i = 0; i < 40; i++) sched.push_back({ 1, false, 0 }); // a still desktop
    sched.push_back({ 1, true, 0 });                               // a content run with the same pixels
    for (int i = 0; i < 10; i++) sched.push_back({ 1, false, 0 });
    sched.push_back({ 1, true, 1 });                               // the block raised: drives move
    for (int i = 0; i < 8; i++) sched.push_back({ 1, false, 1 });
    sched.push_back({ 0, false, 1 });                              // a second run inside one refresh
    sched.push_back({ 2, false, 1 });
    for (int i = 0; i < 35; i++) sched.push_back({ 1, false, 1 });
    sched.push_back({ 1, true, 0 });                               // back to A
    for (int i = 0; i < 60; i++) sched.push_back({ 1, false, 0 });

    ID3D11Device* dev = nullptr; ID3D11DeviceContext* ic = nullptr;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    REQUIRE(SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, &fl, 1, D3D11_SDK_VERSION, &dev, nullptr, &ic)));
    g_device = dev; g_context = ic;
    REQUIRE(InitFaldShaders());
    FaldPanelParams pp; std::string err;
    REQUIRE_MESSAGE(LoadFaldPanelParams(dir + L"/panel.bin", pp, err), err);
    static const char* vsSrc = "struct O { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };"
                               "O main(uint id : SV_VertexID) { O o; o.uv = float2((id << 1) & 2, id & 2);"
                               "o.pos = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1); return o; }";
    ID3DBlob* vsBlob = nullptr;
    REQUIRE(SUCCEEDED(D3DCompile(vsSrc, strlen(vsSrc), "vs", nullptr, nullptr, "main", "vs_5_0", 0, 0, &vsBlob, nullptr)));
    ID3D11VertexShader* vs = nullptr;
    REQUIRE(SUCCEEDED(dev->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &vs)));
    vsBlob->Release();
    const int W = (int)(pp.originX + pp.latW), H = (int)(pp.originY + pp.latH);
    // frame A: 5-nit grey with a 2 x 2-zone 1000-nit block (or <dir>/frame.rgba16f); B: A with a 2 x 2-zone block at 250 nits
    const uint16_t grey = 0x2C00, white = 0x4A40, quarter = 0x4240, one = 0x3C00;
    std::vector<uint16_t> fa((size_t)W * H * 4);
    for (size_t i = 0; i < fa.size(); i += 4) { fa[i] = fa[i + 1] = fa[i + 2] = grey; fa[i + 3] = one; }
    auto block = [&](std::vector<uint16_t>& f, UINT zx, UINT zy, uint16_t v) {
        const UINT x0 = pp.originX + zx * pp.cellW, y0 = pp.originY + zy * pp.cellH;
        for (UINT y = y0; y < y0 + 2 * pp.cellH && y < (UINT)H; y++)
            for (UINT x = x0; x < x0 + 2 * pp.cellW && x < (UINT)W; x++) { size_t o = ((size_t)y * W + x) * 4; f[o] = f[o + 1] = f[o + 2] = v; }
    };
    block(fa, pp.cols / 2 - 1, pp.rows / 2 - 1, white);
    {
        std::ifstream ff(dir + L"/frame.rgba16f", std::ios::binary);
        if (ff) {
            ff.read((char*)fa.data(), (std::streamsize)(fa.size() * sizeof(uint16_t)));
            REQUIRE((size_t)ff.gcount() == fa.size() * sizeof(uint16_t));
        }
    }
    std::vector<uint16_t> fb = fa;
    block(fb, pp.cols / 4, pp.rows / 4, quarter);
    LARGE_INTEGER qf; QueryPerformanceFrequency(&qf);
    const float periodMs = 1000.0f / 60.0f;
    const double periodQpc = (double)periodMs * (double)qf.QuadPart / 1000.0;

    for (int variant = 0; variant < 2; variant++) {
        g_faldClockRestOverride = variant == 0 ? -1 : 0;
        const std::wstring vdir = dir + (variant == 0 ? L"/on" : L"/off");
        CreateDirectoryW(vdir.c_str(), nullptr);
        MonitorContext ctx;
        ctx.width = W; ctx.height = H;
        ctx.isHDREnabled = true;
        ctx.swapchainFormat = DXGI_FORMAT_R16G16B16A16_FLOAT;
        ctx.frameTimeExactMs = periodMs;
        FaldSettings& fs = ctx.hdrColorCorrection.fald;
        fs.enabled = true; fs.paramsPath = dir + L"/panel.bin";
        fs.coreMode = FALD_CORE_MODE_C;
        fs.temporalMode = FALD_TEMPORAL_PANEL; fs.clockParity = -1;
        REQUIRE(FaldEnsureResources(&ctx, fs));
        D3D11_TEXTURE2D_DESC td = {};
        td.Width = (UINT)W; td.Height = (UINT)H; td.MipLevels = 1; td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT; td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET;
        ID3D11Texture2D* target = nullptr; ID3D11RenderTargetView* rtv = nullptr;
        REQUIRE(SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &target)));
        REQUIRE(SUCCEEDED(dev->CreateRenderTargetView(target, nullptr, &rtv)));
        D3D11_VIEWPORT vp = { 0, 0, (float)W, (float)H, 0, 1 };
        std::ofstream schedFile(vdir + L"/schedule.txt");
        const long long t0 = 1000000000ll;
        long long N = 0;
        int rested = 0;
        for (size_t i = 0; i < sched.size(); i++) {
            const std::vector<uint16_t>& frame = sched[i].frame ? fb : fa;
            ic->UpdateSubresource(ctx.fald->inter, 0, nullptr, frame.data(), (UINT)W * 8u, 0);
            ic->RSSetViewports(1, &vp);
            ic->VSSetShader(vs, nullptr, 0);
            ic->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            wchar_t sub[16]; swprintf(sub, 16, L"/r%03u", (unsigned)i);
            const std::wstring rdir = vdir + sub;
            CreateDirectoryW(rdir.c_str(), nullptr);
            {
                std::lock_guard<std::mutex> lk(g_monitorsMutex);
                ctx.faldDumpDir = rdir;
            }
            ctx.faldDumpRequested.store(true);
            N += sched[i].k;
            g_faldTestNowQpc = t0 + (long long)((double)N * periodQpc + 0.5);
            FaldRunPasses(&ctx, rtv, sched[i].content);
            ic->Flush();
            CHECK_FALSE(ctx.faldDumpRequested.load());
            schedFile << i << " " << sched[i].k << " " << (sched[i].content ? 1 : 0) << "\n";
            CHECK(ctx.fald->clkElapsed == (unsigned long long)(ctx.fald->clkSeeded ? 0 : sched[i].k));
            std::ifstream meta(rdir + L"/fald_dump.txt");
            std::string line;
            while (std::getline(meta, line)) if (line.rfind("clock_at_rest 1", 0) == 0) rested++;
        }
        MESSAGE("panel clock at rest on WARP (" << std::string(variant == 0 ? "as shipped" : "never at rest") << "): " << rested << " of "
                << sched.size() << " dumped runs report clock_at_rest 1");
        if (variant == 1) CHECK(rested == 0);
        g_faldTestNowQpc = 0;
        rtv->Release(); target->Release();
        FaldReleaseResources(&ctx);
    }
    vs->Release();
    ReleaseFaldShaders();
    g_context = nullptr; g_device = nullptr;
    ic->ClearState(); ic->Flush();
    ic->Release(); dev->Release();
}

// The shared LED-lag orchestration (shared/fald_temporal.cpp FaldTemporalBeginRun / EndRun) — the overlay and the DWM
// hook both run it, so its routing rules are pinned here without D3D.
TEST_CASE("FALD temporal run plan: routing, resets, panel clock, settle") {
    const long long f = 10000000;              // 10 MHz QPC
    const long long frame = 166667;            // 16.6667 ms
    FaldTemporalState s;
    FaldTemporalSettings ts;
    long long t = 1000000000;
    // off: the instantaneous drive everywhere, no hold
    FaldTemporalRun r = FaldTemporalBeginRun(&s, ts, false, t, f, 16.6667f);
    CHECK_FALSE(r.stateReset); CHECK(r.mode == FALD_TEMPORAL_OFF); CHECK_FALSE(r.panel);
    CHECK(r.trueMap == FALD_MAP_DRIVE); CHECK(r.estMap == FALD_MAP_DRIVE); CHECK(r.debugFiltMap == FALD_MAP_DRIVE);
    CHECK_FALSE(r.resumed);
    FaldTemporalEndRun(&s, r, true);
    CHECK(s.settleLeft == 0u); CHECK_FALSE(FaldTemporalSettlePending(&s));
    // the removed first-order modes (an old host's tuning tail, an old INI) run as off
    for (unsigned int gone : { 1u, 2u }) {
        ts.mode = gone; t += frame; r = FaldTemporalBeginRun(&s, ts, true, t, f, 16.6667f);
        CHECK(r.mode == FALD_TEMPORAL_OFF); CHECK_FALSE(r.panel); CHECK_FALSE(r.stateReset);
        CHECK(r.trueMap == FALD_MAP_DRIVE); CHECK(r.estMap == FALD_MAP_DRIVE);
        FaldTemporalEndRun(&s, r, true);
        CHECK(s.settleLeft == 0u);
    }
    // a gap past FALD_RESUME_GAP_MS reads as a resume
    t += 300 * 10000; r = FaldTemporalBeginRun(&s, ts, false, t, f, 16.6667f);
    CHECK(r.resumed);
    // mode 3 without clock textures runs as off
    ts.mode = FALD_TEMPORAL_PANEL; t += frame; r = FaldTemporalBeginRun(&s, ts, false, t, f, 16.6667f);
    CHECK(r.mode == FALD_TEMPORAL_OFF); CHECK_FALSE(r.panel);
    CHECK(r.trueMap == FALD_MAP_DRIVE); CHECK(r.estMap == FALD_MAP_DRIVE); CHECK(r.debugFiltMap == FALD_MAP_DRIVE);
    FaldTemporalEndRun(&s, r, true);
    CHECK(s.settleLeft == 0u); CHECK_FALSE(FaldTemporalSettlePending(&s));
    // mode 3 with no usable refresh period runs as off (else the settle hold, paid per elapsed refresh, never ends)
    t += frame; r = FaldTemporalBeginRun(&s, ts, true, t, f, 0.0f);
    CHECK(r.mode == FALD_TEMPORAL_OFF); CHECK_FALSE(r.panel);
    FaldTemporalEndRun(&s, r, true);
    CHECK(s.settleLeft == 0u);
    // mode 3 with them: a seeding run (a state reset: the mode changed), then one refresh later the clock maps
    t += frame; r = FaldTemporalBeginRun(&s, ts, true, t, f, 16.6667f);
    CHECK(r.stateReset);
    CHECK(r.panel); CHECK(r.clock.seedStates); CHECK_FALSE(r.clock.bindMaps); CHECK(r.trueMap == FALD_MAP_DRIVE);
    FaldTemporalEndRun(&s, r, true);
    CHECK(s.settleLeft == FaldPanelClockSettleFrames(ts.clockClosure));
    CHECK(FaldTemporalSettlePending(&s));
    t += frame; r = FaldTemporalBeginRun(&s, ts, true, t, f, 16.6667f);
    CHECK(r.clock.runPass); CHECK(r.clock.bindMaps); CHECK(s.clkElapsed == 1ull);
    CHECK(r.trueMap == FALD_MAP_FILTERED); CHECK(r.estMap == FALD_MAP_CLOCK_EST); CHECK(r.debugFiltMap == FALD_MAP_FILTERED);
    const unsigned int held = s.settleLeft;
    FaldTemporalEndRun(&s, r, false);
    CHECK(s.settleLeft == held - 1u);          // mode 3 pays the elapsed refreshes (k = 1)
    FaldTemporalIdle(&s);                      // the layer did not run: all void
    CHECK_FALSE(s.stateValid); CHECK(s.settleLeft == 0u); CHECK(s.lastRunQpc == 0);
    CHECK_FALSE(FaldTemporalSettlePending(nullptr));
}

// The interfaces' FALD rows (act::SetFaldStarField / act::SetFaldDebugView, applied to both modes by EditFaldShared):
// the ranges the classic Corrections rows clamp to, and "changed" only when a value moves.
TEST_CASE("FALD rows: starfield fields clamp to their ranges, views out of range read as the corrected image") {
    FaldStarfieldSettings s;
    CHECK(act::SetFaldStarField(s, act::FaldStarField::Even, 0.5f));
    CHECK(s.even == doctest::Approx(0.5f));
    CHECK_FALSE(act::SetFaldStarField(s, act::FaldStarField::Even, 0.5f));    // the same value: no edit
    CHECK(act::SetFaldStarField(s, act::FaldStarField::Even, 3.0f));
    CHECK(s.even == 1.0f);
    CHECK(act::SetFaldStarField(s, act::FaldStarField::Strength, -1.0f));
    CHECK(s.strength == 0.0f);
    CHECK(act::SetFaldStarField(s, act::FaldStarField::Spread, 9.0f));
    CHECK(s.targetSigma == 4.0f);
    CHECK(s.autoTune);                                                          // none of these is a number AUTO governs
    CHECK(act::SetFaldStarField(s, act::FaldStarField::Keep, 25000.0f));
    CHECK(s.keepNits == 10000.0f);
    CHECK_FALSE(s.autoTune);                                                    // KEEP set by the user: CUSTOM
    CHECK(act::SetFaldStarField(s, act::FaldStarField::Keep, std::nanf("")));
    CHECK(s.keepNits == 0.0f);                                                  // NaN = 0, as the classic rows
    CHECK(act::SetFaldStarField(s, act::FaldStarField::Reach, 3.6f));
    CHECK(s.evenReach == 4u);                                                   // whole zones
    CHECK(act::SetFaldStarField(s, act::FaldStarField::Reach, 99.0f));
    CHECK(s.evenReach == FALD_STAR_EVEN_REACH_MAX);
    CHECK_FALSE(act::SetFaldStarField(s, act::FaldStarField::Reach, (float)FALD_STAR_EVEN_REACH_MAX));
    // REACH and KEEP mean CUSTOM even at the number already stored: the stored one was not the one in effect.
    for (const act::FaldStarField field : { act::FaldStarField::Reach, act::FaldStarField::Keep }) {
        FaldStarfieldSettings a;
        REQUIRE(a.autoTune);
        const float stored = field == act::FaldStarField::Reach ? (float)a.evenReach : a.keepNits;
        CHECK(act::SetFaldStarField(a, field, stored));
        CHECK_FALSE(a.autoTune);
        CHECK(a.evenReach == 8u); CHECK(a.keepNits == 100.0f);
        CHECK_FALSE(act::SetFaldStarField(a, field, stored));                   // now it is
    }
    // Only the field asked for moves.
    const FaldStarfieldSettings d;
    FaldStarfieldSettings t;
    act::SetFaldStarField(t, act::FaldStarField::Spread, 1.25f);
    CHECK(t.targetSigma == doctest::Approx(1.25f));
    CHECK(t.even == d.even);
    CHECK(t.strength == d.strength);
    CHECK(t.keepNits == d.keepNits);
    CHECK(t.evenReach == d.evenReach);
    CHECK(t.enabled == d.enabled);

    FaldSettings f;
    CHECK_FALSE(act::SetFaldDebugView(f, 0));
    CHECK(act::SetFaldDebugView(f, act::kFaldDebugViews - 1));
    CHECK(f.debugMode == act::kFaldDebugViews - 1);
    CHECK(act::SetFaldDebugView(f, act::kFaldDebugViews));                      // out of range: the corrected image
    CHECK(f.debugMode == 0u);
}

// The diagnostic trace next to the exe must not grow without bound on a machine that runs for months.
TEST_CASE("FALD trace: the log rolls over to fald_trace.old.log past 1 MB") {
    struct TraceGuard {
        TraceGuard() { g_faldTraceOverride = 1; }
        ~TraceGuard() { g_faldTraceOverride = -1; }
    } traceGuard;
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring dir(exe);
    dir.erase(dir.find_last_of(L"/\\") + 1);
    const std::wstring log = dir + L"fald_trace.log", old = dir + L"fald_trace.old.log";
    auto sizeOf = [](const std::wstring& p) -> long long {
        WIN32_FILE_ATTRIBUTE_DATA fa = {};
        if (!GetFileAttributesExW(p.c_str(), GetFileExInfoStandard, &fa)) return -1;
        return ((long long)fa.nFileSizeHigh << 32) | fa.nFileSizeLow;
    };
    DeleteFileW(old.c_str());
    {
        std::ofstream f(log, std::ios::trunc | std::ios::binary);
        const std::string block(4096, 'x');
        for (int i = 0; i < 300; i++) f << block;          // 1.2 MB
    }
    REQUIRE(sizeOf(log) > (1ll << 20));

    FaldTrace("after the limit");
    CHECK(sizeOf(old) > (1ll << 20));                       // the full file moved aside
    const long long fresh = sizeOf(log);
    CHECK(fresh > 0);
    CHECK(fresh < 256);                                     // a new file with the one line

    FaldTrace("under the limit");                           // no second rollover
    CHECK(sizeOf(old) > (1ll << 20));
    CHECK(sizeOf(log) > fresh);
    CHECK(sizeOf(log) < 512);
    DeleteFileW(old.c_str());
    DeleteFileW(log.c_str());
}
