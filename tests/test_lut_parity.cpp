// LoadLUT reads a file in one pass with std::from_chars; it replaced a std::istringstream per line. Every file must
// get the same verdict and, when accepted, the same floats bit for bit as the old parser (a frozen copy in
// tests/lut_legacy_loader.h): hand-written edge cases, then fuzzed lines built from awkward tokens.

#include "doctest.h"
#include "lut.h"
#include "lut_legacy_loader.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace {

void WriteBytes(const std::wstring& path, const std::string& text) {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    f.write(text.data(), (std::streamsize)text.size());
}

// Both loaders print on every call; keep the fuzz loop quiet.
struct QuietStreams {
    std::ostringstream sink;
    std::wostringstream wsink;
    std::streambuf* out; std::streambuf* err; std::wstreambuf* werr;
    QuietStreams() : out(std::cout.rdbuf(sink.rdbuf())), err(std::cerr.rdbuf(sink.rdbuf())), werr(std::wcerr.rdbuf(wsink.rdbuf())) {}
    ~QuietStreams() { std::cout.rdbuf(out); std::cerr.rdbuf(err); std::wcerr.rdbuf(werr); }
};

struct Verdict {
    bool ok = false;
    int size = 0;
    std::vector<float> data;
};

Verdict RunNew(const std::wstring& path) {
    Verdict v;
    v.ok = LoadLUT(path, v.data, v.size);
    return v;
}
Verdict RunLegacy(const std::wstring& path) {
    Verdict v;
    v.ok = legacy_lut::LoadLUT(path, v.data, v.size);
    return v;
}

bool SameBits(const std::vector<float>& a, const std::vector<float>& b) {
    return a.size() == b.size() && (a.empty() || memcmp(a.data(), b.data(), a.size() * sizeof(float)) == 0);
}

// Same verdict, and on success the same size and the same bits. Returns a description of the first difference.
std::string Compare(const std::string& text, const wchar_t* ext) {
    const std::wstring path = std::wstring(L"lut_parity_case") + ext;
    WriteBytes(path, text);
    Verdict n, l;
    {
        QuietStreams quiet;
        n = RunNew(path);
        l = RunLegacy(path);
    }
    _wremove(path.c_str());
    if (n.ok != l.ok) return std::string("verdict: new ") + (n.ok ? "accepts" : "rejects") + ", legacy " + (l.ok ? "accepts" : "rejects");
    if (!n.ok) return {};
    if (n.size != l.size) return "size " + std::to_string(n.size) + " vs " + std::to_string(l.size);
    if (!SameBits(n.data, l.data)) {
        for (size_t i = 0; i < n.data.size() && i < l.data.size(); i++) {
            uint32_t a, b;
            memcpy(&a, &n.data[i], 4); memcpy(&b, &l.data[i], 4);
            if (a != b) {
                char msg[128];
                snprintf(msg, sizeof(msg), "value %zu: new %.9g (0x%08X) vs legacy %.9g (0x%08X)", i, n.data[i], a, l.data[i], b);
                return msg;
            }
        }
        return "data length differs";
    }
    return {};
}

int Accepts(const std::string& text, const wchar_t* ext) {
    const std::wstring path = std::wstring(L"lut_parity_accept") + ext;
    WriteBytes(path, text);
    std::vector<float> data;
    int size = 0;
    bool ok;
    {
        QuietStreams quiet;
        ok = LoadLUT(path, data, size);
    }
    _wremove(path.c_str());
    return ok ? size : 0;
}

const char* kRows2[8] = { "0 0 0", "1 0 0", "0 1 0", "1 1 0", "0 0 1", "1 0 1", "0 1 1", "1 1 1" };

std::string Cube2With(const std::string& header, int replaceRow, const std::string& replacement) {
    std::string s = header;
    for (int i = 0; i < 8; i++) s += (i == replaceRow ? replacement : std::string(kRows2[i])) + "\n";
    return s;
}

// The awkward tokens: signs, missing parts, exponent limits, range edges, rounding ties, words, other syntaxes.
const char* kTokens[] = {
    "0", "1", "-0", "+0", "0.5", "+1.5", "+.5", "-.5", ".5", "5.", ".", "+", "-", "+-1", "-+1", "--1", "++1",
    "1e", "1e+", "1e-", "1E5", "1e5", "1e+5", "1e-5", "1.e5", ".e5", "e5", "1e05", "1e0000000005", "1e00000000000000000005",
    "0e12345678", "0e123456789", "1e12345678", "1e-12345678", "0e-123456789", "1e+00000000", "1ee5", "1e5e5", "1e5.5",
    "1e39", "-1e39", "3.4028235e38", "3.40282346e38", "3.4028236e38", "3.40282357e38", "3.4028234664e38", "1e38",
    "1e-38", "1.17549435e-38", "1e-40", "1e-44", "1e-45", "1.4e-45", "1.401298464e-45", "7.006e-46", "7e-46", "1e-46",
    "1e-50", "0.0000000000000000000000000000000000000000000001", "-1e-50", "1.00000005960464477539062",
    "1.000000059604644775390625", "1.0000000596046447753906251", "1.00000017881393432617187", "0.1", "0.3333333333",
    "16777217", "123456789012345678901234567890", "000000000000000000000000000000000000000001.5", "0.00000000000000000001e20",
    "inf", "-inf", "+inf", "INF", "nan", "NaN", "-nan", "infinity", "nan(1)", "0x1p3", "0x10", "0X1", "1,5", "1;",
    "1.5f", "1.5abc", "1d5", "00012.5000", "1#", "#1", "1/2", "1_0", "\xD9\xA1", "1\xC2\xA0", "\xEF\xBB\xBF" "1",
    "4.2", "-123.456", "65535", "1023", "0.999999999999999999999999",
    // Hex: MSVC's stream reads "0x" after the sign as a hex float ('e' is then a digit, 'p' the exponent)
    "0x", "0X", "0x.", "0x.8", "0x1.", "0x1.8p1", "0x1P-2", "-0x10", "+0X1p+3", "0xp1", "0x1p", "0x1p+", "0x1e5",
    "0x1E", "0xG", "00x10", "-00x1", "0x1p200", "0x1p-150", "0x1p-149", "0x1p-126", "0x1.fffffep127", "0x1.ffffffp127",
    "0x1.fffffe8p127", "0x0", "0x0.0p0", "0x000000000000000000000000000001", "0x1.000001p0", "0x1.0000008p0",
    "0x1.00000080000000000000000001p0", "0xffffffffffffffffffffffffffffffff", "0x1p99999999999999999999", "0x1x", "x1",
    "0x1.8e2", "0xAbCdEf", "0x-1", "0x+1", "0 x1", "1e99999999999999999999", "0e99999999999999999999",
    "1e-99999999999999999999",
};
const char* kSeps[] = { " ", " ", "\t", "  ", " \t ", "\v", "\f", "\r", "" };
const char* kLeads[] = { "", "", "", " ", "\t", "  ", "\r", "\v", "\f", "\xEF\xBB\xBF" };
const char* kTrails[] = { "", "", "", " ", "\r", " # c", " junk", "\t1", " 1 2 3", "\v", ",", "\x1A" };

struct Rng {
    uint64_t s;
    explicit Rng(uint64_t seed) : s(seed) {}
    uint32_t Next() { s ^= s << 13; s ^= s >> 7; s ^= s << 17; return (uint32_t)(s >> 11); }
    template <size_t N> const char* Pick(const char* const (&a)[N]) { return a[Next() % N]; }
};

std::string LongDigits(size_t n, char first) {
    std::string s(1, first);
    s += '.';
    for (size_t i = 0; i < n; i++) s += (char)('0' + (i * 7 + 3) % 10);
    return s;
}

}  // namespace

TEST_CASE("LoadLUT parity: hand-written .cube edge cases") {
    std::vector<std::string> cases;
    const std::string h = "LUT_3D_SIZE 2\n";
    // Header forms
    for (const char* hdr : {
             "LUT_3D_SIZE 2\n", "LUT_3D_SIZE  2\n", "LUT_3D_SIZE\t2\n", "LUT_3D_SIZE +2\n", "LUT_3D_SIZE 02\n",
             "LUT_3D_SIZE 2.9\n", "LUT_3D_SIZE 2abc\n", "LUT_3D_SIZE2\n", "LUT_3D_SIZE 0x2\n", "LUT_3D_SIZE -2\n",
             "LUT_3D_SIZE\n", "LUT_3D_SIZE 0000000000000000000000000000000000000002\n", "LUT_3D_SIZE 4294967298\n",
             "LUT_3D_SIZE 99999999999999999999\n", "LUT_3D_SIZE -99999999999\n", "LUT_3D_SIZE \v2\n", "LUT_3D_SIZE + 2\n",
             "LUT_3D_SIZE 2\r\n", "\xEF\xBB\xBFLUT_3D_SIZE 2\n", "\xEF\xBB\xBF  LUT_3D_SIZE 2\n", "  \tLUT_3D_SIZE 2\n",
             "\r LUT_3D_SIZE 2\n", "\vLUT_3D_SIZE 2\n", "lut_3d_size 2\n", "LUT_3D_SIZE 1\n", "LUT_3D_SIZE 129\n",
             "LUT_3D_SIZE 3\nLUT_3D_SIZE 2\n", "LUT_3D_SIZE 2\nLUT_3D_SIZE 3\n", "# c\nTITLE \"x\"\nLUT_3D_SIZE 2\n",
             "TITLE\nLUT_1D_SIZE 1024\nLUT_1D_INPUT_RANGE 0 1\nLUT_3D_SIZE 2\n", "LUT_3D_INPUT_RANGE 0 1\nLUT_3D_SIZE 2\n",
             "\n\n\r\n \n\t\nLUT_3D_SIZE 2\n\n", "TITLE 1 2 3\nLUT_3D_SIZE 2\n", "TITLEX 1 2 3\nLUT_3D_SIZE 2\n",
             "DOMAIN_MIN 0 0 0\nDOMAIN_MAX 1 1 1\nLUT_3D_SIZE 2\n", "DOMAIN_MIN 0.0000001 0 0\nLUT_3D_SIZE 2\n",
             "DOMAIN_MIN 0.000002 0 0\nLUT_3D_SIZE 2\n", "DOMAIN_MIN -0.0000009 0 0\nLUT_3D_SIZE 2\n",
             "DOMAIN_MIN 0 0\nLUT_3D_SIZE 2\n", "DOMAIN_MIN 0 0 0 junk\nLUT_3D_SIZE 2\n", "DOMAIN_MIN+0 0 0\nLUT_3D_SIZE 2\n",
             "DOMAIN_MINX 0 0 0\nLUT_3D_SIZE 2\n", "DOMAIN_MIN\t0\t0\t0\r\nLUT_3D_SIZE 2\n", "DOMAIN_MIN0 0 0\nLUT_3D_SIZE 2\n",
             "DOMAIN_MAX 1.0 1.0 1.0\nLUT_3D_SIZE 2\n", "DOMAIN_MAX 1.0000001 1 1\nLUT_3D_SIZE 2\n",
             "DOMAIN_MAX 1.000002 1 1\nLUT_3D_SIZE 2\n", "DOMAIN_MAX 1e0 +1 10e-1\nLUT_3D_SIZE 2\n",
             "DOMAIN_MAX 1 1 inf\nLUT_3D_SIZE 2\n", "DOMAIN_MAX 2 2 2\nLUT_3D_SIZE 2\n", "DOMAIN_MAX 1e39 1 1\nLUT_3D_SIZE 2\n",
             "DOMAIN_MAX 1 1 1e\nLUT_3D_SIZE 2\n", "DOMAIN_MAX 1,1,1\nLUT_3D_SIZE 2\n", "  DOMAIN_MAX 1 1 1\nLUT_3D_SIZE 2\n",
             "LUT_3D_SIZE 2\nDOMAIN_MAX 1 1 1\n", "DOMAIN_MAX 1 1 1e-50\nLUT_3D_SIZE 2\n",
         }) {
        cases.push_back(Cube2With(hdr, -1, ""));
    }
    // Body forms (one row replaced; seven ordinary rows around it)
    for (const char* row : {
             "+1 +1 +1", "+.5 -.5 .5", "1e0 1E0 1e+0", "1.e0 1. 1", "  1 1 1", "\t1\t1\t1", "1 1 1\r", "1 1 1 trailing",
             "1 1 1 # comment", "1,1,1", "1 1", "1 1 1e", "inf 1 1", "nan 1 1", "1 1 1e39", "1e-50 1e-45 1e-40",
             "-0 -0 -0", "0x1 0 0", "1-1-1", "1.5.5 1", "\v1 1 1", "\f1 1 1", "1\v1\v1", "", "#1 1 1", "TITLE", "1 1 1\x1A",
         }) {
        for (int at : { 0, 3, 7 }) cases.push_back(Cube2With(h, at, row));
        cases.push_back(Cube2With(h, -1, "") + row + "\n");   // an extra row: accepted only if it does not parse
    }
    // Line endings, BOM placement, no final newline, NUL bytes
    {
        std::string crlf = "LUT_3D_SIZE 2\r\n";
        for (const char* r : kRows2) crlf += std::string(r) + "\r\n";
        cases.push_back(crlf);
        std::string noFinal = Cube2With(h, -1, "");
        noFinal.pop_back();
        cases.push_back(noFinal);
        cases.push_back("\xEF\xBB\xBF" + Cube2With(h, -1, ""));
        cases.push_back("\xEF\xBB\xBF\n" + Cube2With(h, -1, ""));
        cases.push_back("\xEF\xBB" + Cube2With(h, -1, ""));
        cases.push_back(Cube2With(h, -1, "") + "\xEF\xBB\xBF" "1 1 1\n");
        std::string nul = Cube2With(h, 2, std::string("0 1\0 0", 6));
        cases.push_back(nul);
        cases.push_back(Cube2With(h, -1, "") + std::string("\0\0\0", 3));
        std::string cr = "LUT_3D_SIZE 2\r";
        for (const char* r : kRows2) cr += std::string(r) + "\r";   // old Mac line ends: one line
        cases.push_back(cr);
        cases.push_back("\n");
        cases.push_back(" ");
        cases.push_back("LUT_3D_SIZE 2");
    }
    // Long mantissas (rounding past the stream's significant-digit limit)
    for (size_t n : { 30, 40, 100, 767, 768, 769, 800, 2000 }) {
        cases.push_back(Cube2With(h, 1, LongDigits(n, '0') + " " + LongDigits(n, '1') + " " + LongDigits(n, '9')));
    }

    for (size_t i = 0; i < cases.size(); i++) {
        const std::string diff = Compare(cases[i], L".cube");
        CAPTURE(i);
        CAPTURE(cases[i]);
        CHECK_MESSAGE(diff.empty(), diff);
    }
}

TEST_CASE("LoadLUT parity: fuzzed .cube rows (awkward tokens, separators, indentation, trailing text)") {
    Rng rng(0x5EED1234ABCDull);
    int accepted = 0, rejected = 0;
    for (int iter = 0; iter < 4000; iter++) {
        std::string row = rng.Pick(kLeads);
        for (int t = 0; t < 3; t++) {
            row += rng.Pick(kTokens);
            if (t < 2) row += rng.Pick(kSeps);
        }
        row += rng.Pick(kTrails);
        // Seven ordinary rows and this one: a parse in one parser only shows as a different verdict.
        const int at = (int)(rng.Next() % 8);
        const std::string text = Cube2With("LUT_3D_SIZE 2\n", at, (rng.Next() & 3) ? row : row + "\r");
        const std::string diff = Compare(text, L".cube");
        CAPTURE(iter);
        CAPTURE(row);
        CHECK_MESSAGE(diff.empty(), diff);
        if (diff.empty()) (Accepts(text, L".cube") ? accepted : rejected)++;
    }
    // Both outcomes are exercised, not just rejections.
    MESSAGE("fuzzed rows: " << accepted << " accepted, " << rejected << " rejected by both");
    CHECK(accepted > 200);
    CHECK(rejected > 200);
}

TEST_CASE("LoadLUT parity: the same token rules in DOMAIN lines and in eeColor .txt rows") {
    Rng rng(0xD0A1Aull);
    for (int iter = 0; iter < 1500; iter++) {
        std::string d = std::string(rng.Next() & 1 ? "DOMAIN_MIN" : "DOMAIN_MAX") + rng.Pick(kSeps);
        for (int t = 0; t < 3; t++) { d += rng.Pick(kTokens); if (t < 2) d += rng.Pick(kSeps); }
        d += rng.Pick(kTrails);
        const std::string diff = Compare(Cube2With(d + "\nLUT_3D_SIZE 2\n", -1, ""), L".cube");
        CAPTURE(d);
        CHECK_MESSAGE(diff.empty(), diff);
    }
    // eeColor: no indentation strip before the row, '#' only in column 0. One fuzzed row among 65^3 - 1 others.
    std::string base;
    base.reserve(65 * 65 * 65 * 20);
    for (int b = 0; b < 65; b++)
        for (int g = 0; g < 65; g++)
            for (int r = 0; r < 65; r++) {
                if (b == 64 && g == 64 && r == 64) break;
                base += std::to_string(r * 1023) + " " + std::to_string(g * 1023) + " " + std::to_string(b * 1023) + "\n";
            }
    for (int iter = 0; iter < 60; iter++) {
        std::string row = rng.Pick(kLeads);
        for (int t = 0; t < 3; t++) { row += rng.Pick(kTokens); if (t < 2) row += rng.Pick(kSeps); }
        row += rng.Pick(kTrails);
        const std::string diff = Compare(base + row + "\n", L".txt");
        CAPTURE(row);
        CHECK_MESSAGE(diff.empty(), diff);
    }
    for (const char* row : { "65535 65535 65535", "  65535 65535 65535", "#65535 65535 65535", "", "1 1 1", "1.5 1.5 1.5",
                             "1.4 1.4 1.4", "inf 1 1", "65535 65535 65535\r" }) {
        CAPTURE(row);
        const std::string diff = Compare(base + row + "\n", L".txt");
        CHECK_MESSAGE(diff.empty(), diff);
    }
    // One row too many and one too few
    CHECK(Compare(base + "65535 65535 65535\n1 1 1\n", L".txt").empty());
    CHECK(Compare(base, L".txt").empty());
}

TEST_CASE("LoadLUT: eeColor .txt normalisation keeps alpha exactly 1.0 and divides RGB by the maximum") {
    std::string text = "# eeColor\n\n";
    for (int b = 0; b < 65; b++)
        for (int g = 0; g < 65; g++)
            for (int r = 0; r < 65; r++)
                text += std::to_string(r * 1023) + "\t" + std::to_string(g * 1023) + " " + std::to_string(b * 1023) + "\r\n";
    const std::wstring path = L"lut_parity_ee.txt";
    WriteBytes(path, text);
    std::vector<float> data;
    int size = 0;
    bool ok;
    {
        QuietStreams quiet;
        ok = LoadLUT(path, data, size);
    }
    REQUIRE(ok);
    CHECK(size == 65);
    REQUIRE(data.size() == (size_t)65 * 65 * 65 * 4);
    bool alphaOne = true;
    for (size_t i = 3; i < data.size(); i += 4) alphaOne = alphaOne && data[i] == 1.0f;
    CHECK(alphaOne);
    const size_t last = ((size_t)65 * 65 * 65 - 1) * 4;
    CHECK(data[last] == 1.0f);
    CHECK(data[4] == doctest::Approx(1023.0f / 65472.0f));
    CHECK(Compare(text, L".txt").empty());
    _wremove(path.c_str());
}

TEST_CASE("LoadLUT parity: large cubes in several number formats, and the speed-up") {
    Rng rng(0xB16CBull);
    const char* fmts[] = { "%.6f %.6f %.6f\n", "%.9g %.9g %.9g\n", "%e %e %e\n", "  %+.7f\t%+.7f\t%+.7f\r\n" };
    for (const char* fmt : fmts) {
        std::string text = "TITLE \"big\"\nDOMAIN_MIN 0 0 0\nDOMAIN_MAX 1 1 1\nLUT_3D_SIZE 65\n";
        text.reserve(65 * 65 * 65 * 40);
        char buf[160];
        for (int i = 0; i < 65 * 65 * 65; i++) {
            const float a = (rng.Next() % 2000001) / 1000000.0f - 0.5f;
            const float b = (rng.Next() % 1000001) / 999999.0f;
            const float c = (float)(rng.Next() % 100000) * 1.2345e-4f;
            snprintf(buf, sizeof(buf), fmt, a, b, c);
            text += buf;
        }
        const std::wstring path = L"lut_parity_big.cube";
        WriteBytes(path, text);
        Verdict n, l;
        double newMs = 0, legacyMs = 0;
        {
            QuietStreams quiet;
            auto t0 = std::chrono::steady_clock::now();
            n = RunNew(path);
            auto t1 = std::chrono::steady_clock::now();
            l = RunLegacy(path);
            auto t2 = std::chrono::steady_clock::now();
            newMs = std::chrono::duration<double, std::milli>(t1 - t0).count();
            legacyMs = std::chrono::duration<double, std::milli>(t2 - t1).count();
        }
        _wremove(path.c_str());
        std::string format = fmt;
        while (!format.empty() && (format.back() == '\n' || format.back() == '\r')) format.pop_back();
        CAPTURE(format);
        REQUIRE(n.ok);
        REQUIRE(l.ok);
        CHECK(n.size == 65);
        CHECK(SameBits(n.data, l.data));
        MESSAGE("65^3 cube (" << format << "): LoadLUT " << newMs << " ms, legacy parser " << legacyMs << " ms");
    }
}

TEST_CASE("LoadLUT parity: the exact short-decimal path at its edges (significand up to 2^24, 10^-10..10^10)") {
    // Random significands and powers of ten around the fast path's limits, written as "M e S" and with the
    // decimal point placed in the digits (leading / trailing zeros added): 33^3 entries, 3 values each.
    Rng rng(0xFA57Full);
    std::string text = "LUT_3D_SIZE 33\n";
    const int n = 33 * 33 * 33;
    for (int i = 0; i < n; i++) {
        for (int c = 0; c < 3; c++) {
            uint32_t m;
            switch (rng.Next() % 4) {
                case 0: m = rng.Next() % 1000; break;
                case 1: m = (1u << 24) - 50 + rng.Next() % 100; break;   // both sides of 2^24
                case 2: m = rng.Next() % (1u << 24); break;
                default: m = rng.Next() % 2000000000u; break;            // past it: the slow path
            }
            const int scale = (int)(rng.Next() % 25) - 12;               // -12..12: both sides of +-10
            std::string digits = std::to_string(m);
            std::string tok;
            switch (rng.Next() % 3) {
                case 0: tok = digits + "e" + std::to_string(scale); break;
                case 1: {
                    // Place the point so the value is m * 10^scale: digits . (pad with zeros as needed)
                    const int intLen = (int)digits.size() + scale;
                    if (intLen <= 0) tok = "0." + std::string((size_t)-intLen, '0') + digits;
                    else if (intLen >= (int)digits.size()) tok = digits + std::string((size_t)(intLen - digits.size()), '0') + ".0";
                    else tok = digits.substr(0, (size_t)intLen) + "." + digits.substr((size_t)intLen);
                    break;
                }
                default: tok = "000" + digits + "00e" + std::to_string(scale - 2); break;
            }
            if (rng.Next() & 1) tok = "-" + tok;
            text += tok;
            text += (c < 2) ? ' ' : '\n';
        }
    }
    const std::string diff = Compare(text, L".cube");
    CHECK_MESSAGE(diff.empty(), diff);
    CHECK(Accepts(text, L".cube") == 33);
}

TEST_CASE("LoadLUT: explicit accept / reject rules") {
    const std::string h = "LUT_3D_SIZE 2\n";
    CHECK(Accepts(Cube2With("\xEF\xBB\xBF   LUT_3D_SIZE 2\n", -1, ""), L".cube") == 2);   // BOM + indentation
    CHECK(Accepts(Cube2With(h, 2, "+0.0 +1e0 +.0"), L".cube") == 2);                   // leading '+'
    CHECK(Accepts(Cube2With(h, 4, "0e0 0.0E+00 1.0e-0"), L".cube") == 2);              // scientific
    CHECK(Accepts(Cube2With(h, 0, "nan 0 0"), L".cube") == 0);                         // a row that does not parse
    CHECK(Accepts(Cube2With(h, 0, "0 0 inf"), L".cube") == 0);
    CHECK(Accepts(Cube2With(h, 0, "0 0 1e39"), L".cube") == 0);                        // out of float range
    CHECK(Accepts(Cube2With(h, -1, "") + "1 1 1\n", L".cube") == 0);                   // one entry too many
    CHECK(Accepts(Cube2With(h, -1, "").substr(0, Cube2With(h, -1, "").size() - 6), L".cube") == 0);   // one too few
    CHECK(Accepts(Cube2With("DOMAIN_MIN 0 0 0\nDOMAIN_MAX 1 1 1.0000001\n" + h, -1, ""), L".cube") == 2);
    CHECK(Accepts(Cube2With("DOMAIN_MAX 1 1 1.00001\n" + h, -1, ""), L".cube") == 0);
    CHECK(Accepts(Cube2With("DOMAIN_MIN 0 0 -0.00001\n" + h, -1, ""), L".cube") == 0);
    CHECK(Accepts(Cube2With("DOMAIN_MIN 0 0\n" + h, -1, ""), L".cube") == 0);
    CHECK(Accepts("", L".cube") == 0);
}
