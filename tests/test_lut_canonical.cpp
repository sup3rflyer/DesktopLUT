// T1.5: hook mode stages a canonical .cube written from the host's own parse (LoadLUT) instead of the
// user's file. Round trip through the DLL's REAL parser (dwm_hook/hook_lut.cpp ParseLUT, compiled into
// this test exe): every file the host accepts must reach the DLL value-for-value — the DLL's parser
// (header first, unindented lines, no BOM) used to skip such files silently while the host said "Active".

#include "doctest.h"
#include "lut.h"
#include "../dwm_hook/hook_lut.h"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>
#include <vector>

// hook_lut.cpp links against two DLL-side symbols ParseLUT never uses.
bool isWindows11_25h2 = false;
void GetMonitorPositionFromContext(void*, int& left, int& top) { left = 0; top = 0; }

namespace {

void WriteText(const char* path, const std::string& text) {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    f.write(text.data(), (std::streamsize)text.size());
}

std::wstring Wide(const char* s) { return std::wstring(s, s + strlen(s)); }

// Host parse -> canonical text -> file -> DLL parse; true when the DLL holds exactly the host's data.
bool RoundTripsExactly(const char* srcPath, int* sizeOut = nullptr) {
    std::vector<float> host;
    int size = 0;
    if (!LoadLUT(Wide(srcPath), host, size)) return false;
    const std::string canon = CanonicalCubeText(host, size);
    if (canon.empty()) return false;
    const char* stagedPath = "lut_canonical_staged.cube";
    WriteText(stagedPath, canon);
    lutData dll{};
    char name[64];
    snprintf(name, sizeof(name), "%s", stagedPath);
    const bool parsed = ParseLUT(&dll, name);
    std::remove(stagedPath);
    if (!parsed) return false;
    bool same = (dll.size == size);
    const size_t n = (size_t)size * size * size;
    for (size_t i = 0; same && i < n; i++)
        for (int c = 0; c < 3; c++)
            if (dll.rawLut[i * 4 + c] != host[i * 4 + c]) { same = false; break; }   // exact, not approximate
    free(dll.rawLut);
    if (sizeOut) *sizeOut = size;
    return same;
}

// A 2^3 cube with awkward-but-valid values (exponents, negatives, HDR scale), in the given layout.
std::string Cube2(const std::string& header, const std::string& indent) {
    const char* rows[8] = { "0 0 0", "1.25e-07 0 0", "0 -0.25 0", "0.333333343 1 0",
                            "0 0 12.5", "1 0 1", "0 1 1", "1 1 1" };
    std::string s = header;
    for (const char* r : rows) s += indent + r + "\n";
    return s;
}

}  // namespace

TEST_CASE("Canonical cube: a file only the host could read reaches the DLL value-for-value") {
    // BOM + indented header + indented data + explicit default DOMAIN + TITLE + comments: LoadLUT reads it,
    // the DLL's parser does not (its header match needs column 0).
    const char* path = "lut_canonical_quirky.cube";
    WriteText(path, Cube2("\xEF\xBB\xBF# made by a tool\n  TITLE \"quirky\"\n  DOMAIN_MIN 0 0 0\n"
                          "  DOMAIN_MAX 1.0 1.0 1.0\n  LUT_3D_SIZE 2\n", "    "));
    lutData direct{};
    char name[64];
    snprintf(name, sizeof(name), "%s", path);
    const bool dllReadsOriginal = ParseLUT(&direct, name);
    if (dllReadsOriginal) free(direct.rawLut);
    CHECK_FALSE(dllReadsOriginal);   // the bug: staged verbatim, this applied nothing

    int size = 0;
    CHECK(RoundTripsExactly(path, &size));
    CHECK(size == 2);
    std::remove(path);
}

TEST_CASE("Canonical cube: eeColor .txt reaches the DLL (its 0..65535 scale normalised by the host)") {
    const char* path = "lut_canonical_eecolor.txt";
    std::string text;
    text.reserve(65 * 65 * 65 * 18);
    for (int b = 0; b < 65; b++)
        for (int g = 0; g < 65; g++)
            for (int r = 0; r < 65; r++)
                text += std::to_string(r * 1023) + " " + std::to_string(g * 1023) + " " + std::to_string(b * 1023) + "\n";
    WriteText(path, text);
    int size = 0;
    CHECK(RoundTripsExactly(path, &size));
    CHECK(size == 65);
    std::remove(path);
}

TEST_CASE("Canonical cube: canonical text is locale-free, header first, one unindented entry per line") {
    std::vector<float> data;
    for (int i = 0; i < 8; i++) { data.push_back(0.5f); data.push_back(-1e-7f); data.push_back(1234.5f); data.push_back(1.0f); }
    const std::string text = CanonicalCubeText(data, 2);
    REQUIRE_FALSE(text.empty());
    const size_t header = text.find("LUT_3D_SIZE 2\n");
    REQUIRE(header != std::string::npos);
    const std::string body = text.substr(header);
    CHECK(body.find(',') == std::string::npos);   // never a decimal comma
    CHECK(text.find("\n ") == std::string::npos);
    CHECK(text.find("\n0.5 -1e-07 1234.5\n") != std::string::npos);
    // Invalid input yields nothing to stage
    CHECK(CanonicalCubeText(data, 3).empty());
    std::vector<float> bad = data;
    bad[1] = std::numeric_limits<float>::infinity();
    CHECK(CanonicalCubeText(bad, 2).empty());
}

TEST_CASE("LoadLUT: a non-default DOMAIN is rejected (both renderers assume the 0..1 input domain)") {
    const char* path = "lut_canonical_domain.cube";
    WriteText(path, Cube2("LUT_3D_SIZE 2\nDOMAIN_MAX 2 2 2\n", ""));
    std::vector<float> data;
    int size = 0;
    CHECK_FALSE(LoadLUT(Wide(path), data, size));
    WriteText(path, Cube2("LUT_3D_SIZE 2\nDOMAIN_MIN -0.5 0 0\n", ""));
    CHECK_FALSE(LoadLUT(Wide(path), data, size));
    WriteText(path, Cube2("LUT_3D_SIZE 2\nDOMAIN_MIN 0.0 0.0 0.0\nDOMAIN_MAX 1 1 1\n", ""));
    CHECK(LoadLUT(Wide(path), data, size));
    std::remove(path);
}

// ============================================================================
// The binary staged LUT (shared/dwm_hook_lut_bin.h): what hook mode stages now
// ============================================================================

#include "../shared/dwm_hook_lut_bin.h"
#include <cstring>
#include <limits>
#include <windows.h>

namespace {

void WriteRaw(const char* path, const void* data, size_t size) {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    f.write((const char*)data, (std::streamsize)size);
}

// ParseLUT on these bytes; on success the parsed lut (caller frees rawLut). On failure the lut must be untouched.
bool ParseBytes(const std::vector<unsigned char>& bytes, lutData& out, bool* untouched = nullptr) {
    const char* path = "lut_bin_case.dlut";
    WriteRaw(path, bytes.data(), bytes.size());
    lutData lut{};
    float sentinel = 0.0f;
    lut.size = -7;
    lut.rawLut = &sentinel;
    char name[64];
    snprintf(name, sizeof(name), "%s", path);
    const bool ok = ParseLUT(&lut, name);
    std::remove(path);
    if (untouched) *untouched = (lut.size == -7 && lut.rawLut == &sentinel);
    if (ok) out = lut;
    return ok;
}

std::vector<float> PatternLut(int n) {
    std::vector<float> d;
    d.reserve((size_t)n * n * n * 4);
    for (int b = 0; b < n; b++)
        for (int g = 0; g < n; g++)
            for (int r = 0; r < n; r++) {
                d.push_back(r / (float)(n - 1) * 1.0000001f);
                d.push_back(-0.25f + g * 0.1f);
                d.push_back(b * 12.5f + 1e-7f);
                d.push_back(1.0f);
            }
    return d;
}

bool ParsedEquals(const lutData& lut, const std::vector<float>& host, int size) {
    if (lut.size != size || !lut.rawLut) return false;
    return memcmp(lut.rawLut, host.data(), host.size() * sizeof(float)) == 0;   // all four channels, bit for bit
}

}  // namespace

TEST_CASE("Binary LUT: header layout and SerializeBinaryLut's refusals") {
    CHECK(sizeof(DlutBinHeader) == 16);
    const std::vector<float> d = PatternLut(2);
    const std::vector<unsigned char> bin = SerializeBinaryLut(d, 2);
    REQUIRE(bin.size() == 16 + 8 * 16);
    CHECK(memcmp(bin.data(), "DLUTBIN1", 8) == 0);
    uint32_t size = 0, reserved = 1;
    memcpy(&size, bin.data() + 8, 4);
    memcpy(&reserved, bin.data() + 12, 4);
    CHECK(size == 2);
    CHECK(reserved == 0);
    CHECK(memcmp(bin.data() + 16, d.data(), d.size() * sizeof(float)) == 0);
    CHECK(DlutBinFileBytes(2) == bin.size());
    CHECK(DlutBinFileBytes(1) == 0);
    CHECK(DlutBinFileBytes(129) == 0);
    CHECK(DlutBinFileBytes(128) == 16 + (size_t)128 * 128 * 128 * 16);

    CHECK(SerializeBinaryLut(d, 1).empty());
    CHECK(SerializeBinaryLut(d, 3).empty());                       // data is not 3^3 * 4
    CHECK(SerializeBinaryLut(PatternLut(2), 129).empty());
    CHECK(SerializeBinaryLut({}, 2).empty());
    std::vector<float> bad = d;
    bad.pop_back();
    CHECK(SerializeBinaryLut(bad, 2).empty());
    for (float v : { std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity(),
                     -std::numeric_limits<float>::infinity() }) {
        bad = d;
        bad[5] = v;
        CHECK(SerializeBinaryLut(bad, 2).empty());
    }
    bad = d;
    bad[7] = 0.0f;   // alpha
    CHECK(SerializeBinaryLut(bad, 2).empty());
}

TEST_CASE("Binary LUT: host parse -> binary -> the DLL's ParseLUT, bit for bit (2^3, 33^3, eeColor, quirky .cube)") {
    for (int n : { 2, 33 }) {
        const std::vector<float> d = PatternLut(n);
        lutData lut{};
        REQUIRE(ParseBytes(SerializeBinaryLut(d, n), lut));
        CHECK(ParsedEquals(lut, d, n));
        free(lut.rawLut);
    }
    // Through LoadLUT: the files the text staging was fixed for (T1.5) arrive exactly as the host read them.
    const char* quirky = "lut_bin_quirky.cube";
    WriteText(quirky, Cube2("\xEF\xBB\xBF# made by a tool\n  TITLE \"quirky\"\n  DOMAIN_MIN 0 0 0\n"
                            "  DOMAIN_MAX 1.0 1.0 1.0\n  LUT_3D_SIZE 2\n", "    "));
    const char* ee = "lut_bin_eecolor.txt";
    {
        std::string text;
        for (int b = 0; b < 65; b++)
            for (int g = 0; g < 65; g++)
                for (int r = 0; r < 65; r++)
                    text += std::to_string(r * 1023) + " " + std::to_string(g * 1023) + " " + std::to_string(b * 1023) + "\n";
        WriteText(ee, text);
    }
    for (const char* src : { quirky, ee }) {
        CAPTURE(src);
        std::vector<float> host;
        int size = 0;
        REQUIRE(LoadLUT(Wide(src), host, size));
        lutData lut{};
        REQUIRE(ParseBytes(SerializeBinaryLut(host, size), lut));
        CHECK(ParsedEquals(lut, host, size));
        free(lut.rawLut);
        std::remove(src);
    }
}

TEST_CASE("Binary LUT: ParseLUT refuses a damaged file and keeps nothing") {
    const std::vector<float> d = PatternLut(3);
    const std::vector<unsigned char> good = SerializeBinaryLut(d, 3);
    REQUIRE_FALSE(good.empty());
    auto refused = [](const std::vector<unsigned char>& bytes) {
        lutData lut{};
        bool untouched = false;
        const bool ok = ParseBytes(bytes, lut, &untouched);
        if (ok) free(lut.rawLut);
        return !ok && untouched;
    };
    std::vector<unsigned char> b;
    // Truncated: by one byte, by one float, header only, magic only, part of the header
    for (size_t cut : { (size_t)1, (size_t)4, (size_t)16, good.size() - 16, good.size() - 8, good.size() - 12 }) {
        CAPTURE(cut);
        b.assign(good.begin(), good.end() - cut);
        CHECK(refused(b));
    }
    // Extra bytes
    b = good; b.push_back(0);
    CHECK(refused(b));
    b = good; b.insert(b.end(), 64, 0);
    CHECK(refused(b));
    // Bad size words (including ones whose N^3 * 16 would overflow 32 bits), reserved word set
    for (uint32_t n : { 0u, 1u, 129u, 4096u, 0x80000000u, 0xFFFFFFFFu, 2u, 4u }) {
        CAPTURE(n);
        b = good;
        memcpy(b.data() + 8, &n, 4);
        CHECK(refused(b));   // 2 and 4 are valid sizes, but not this file's length
    }
    b = good;
    b[12] = 1;
    CHECK(refused(b));
    // Non-finite RGB, alpha other than 1
    const float bads[] = { std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::signaling_NaN(),
                           std::numeric_limits<float>::infinity(), -std::numeric_limits<float>::infinity() };
    for (float v : bads) {
        for (size_t at : { (size_t)0, (size_t)1, (size_t)2, d.size() - 2 }) {
            b = good;
            memcpy(b.data() + 16 + at * 4, &v, 4);
            CHECK(refused(b));
        }
    }
    for (float alpha : { 0.0f, 0.99999994f, 2.0f, std::numeric_limits<float>::quiet_NaN() }) {
        b = good;
        memcpy(b.data() + 16 + (d.size() - 1) * 4, &alpha, 4);
        CHECK(refused(b));
    }
    // A damaged magic is a text file to the DLL: it has no LUT_3D_SIZE line, so it is refused too.
    b = good; b[7] = '2';
    CHECK(refused(b));
    // Empty file
    CHECK(refused({}));
    // The intact file still parses (the cases above refused for their damage, not for the fixture).
    lutData lut{};
    REQUIRE(ParseBytes(good, lut));
    CHECK(ParsedEquals(lut, d, 3));
    free(lut.rawLut);
}

TEST_CASE("Binary LUT: a text .cube without the magic still takes the DLL's text parser") {
    // Canonical text written by the older host, CRLF and LF, and a short file shorter than the magic.
    const std::vector<float> d = PatternLut(2);
    const std::string canon = CanonicalCubeText(d, 2);
    REQUIRE_FALSE(canon.empty());
    std::string crlf;
    for (char c : canon) { if (c == '\n') crlf += '\r'; crlf += c; }
    const std::string* texts[] = { &canon, &crlf };
    for (const std::string* text : texts) {
        const char* path = "lut_bin_text.cube";
        WriteText(path, *text);
        lutData lut{};
        char name[64];
        snprintf(name, sizeof(name), "%s", path);
        REQUIRE(ParseLUT(&lut, name));
        CHECK(lut.size == 2);
        CHECK(memcmp(lut.rawLut, d.data(), d.size() * sizeof(float)) == 0);
        free(lut.rawLut);
        std::remove(path);
    }
    WriteText("lut_bin_short.cube", "DLUT");
    lutData lut{};
    char name[64];
    snprintf(name, sizeof(name), "%s", "lut_bin_short.cube");
    CHECK_FALSE(ParseLUT(&lut, name));
    std::remove("lut_bin_short.cube");
}

TEST_CASE("Binary LUT: AddLUTs picks up .dlut and .cube by position, and nothing else in the folder") {
    char dir[MAX_PATH];
    snprintf(dir, sizeof(dir), "lut_bin_addluts_%lu", GetCurrentProcessId());
    CreateDirectoryA(dir, nullptr);
    char sub[MAX_PATH + 16];
    snprintf(sub, sizeof(sub), "%s\\fald", dir);
    CreateDirectoryA(sub, nullptr);
    auto put = [&](const char* name, const void* data, size_t size) {
        char p[MAX_PATH + 64];
        snprintf(p, sizeof(p), "%s\\%s", dir, name);
        WriteRaw(p, data, size);
    };
    const std::vector<float> d2 = PatternLut(2), d3 = PatternLut(3);
    const std::vector<unsigned char> b2 = SerializeBinaryLut(d2, 2), b3 = SerializeBinaryLut(d3, 3);
    const std::string canon = CanonicalCubeText(d2, 2);
    put("0_0.dlut", b2.data(), b2.size());
    put("-1920_0_hdr.dlut", b3.data(), b3.size());
    put("2560_-200.cube", canon.data(), canon.size());
    put("100_100.dlut", b3.data(), b3.size() - 1);   // damaged: skipped, the rest still load
    put("monitors.dat", "0 0 2560 1440 1\n", 16);
    put("host.pid", "1234\n", 5);
    char fald[MAX_PATH + 64];
    snprintf(fald, sizeof(fald), "%s\\0_0.bin", sub);
    WriteRaw(fald, "junk", 4);

    const int savedNum = numLuts;
    lutData* savedLuts = luts;
    numLuts = 0;
    luts = NULL;
    REQUIRE(AddLUTs(dir));
    CHECK(numLuts == 3);
    int seen = 0;
    for (int i = 0; i < numLuts; i++) {
        const lutData& l = luts[i];
        if (l.left == 0 && l.top == 0) { seen |= 1; CHECK_FALSE(l.isHdr); CHECK(ParsedEquals(l, d2, 2)); }
        else if (l.left == -1920 && l.top == 0) { seen |= 2; CHECK(l.isHdr); CHECK(ParsedEquals(l, d3, 3)); }
        else if (l.left == 2560 && l.top == -200) { seen |= 4; CHECK_FALSE(l.isHdr); CHECK(ParsedEquals(l, d2, 2)); }
        free(l.rawLut);
    }
    CHECK(seen == 7);
    free(luts);
    numLuts = savedNum;
    luts = savedLuts;

    for (const char* f : { "0_0.dlut", "-1920_0_hdr.dlut", "2560_-200.cube", "100_100.dlut", "monitors.dat", "host.pid" }) {
        char p[MAX_PATH + 64];
        snprintf(p, sizeof(p), "%s\\%s", dir, f);
        DeleteFileA(p);
    }
    DeleteFileA(fald);
    RemoveDirectoryA(sub);
    RemoveDirectoryA(dir);
}
