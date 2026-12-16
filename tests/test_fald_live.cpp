// FALD panel file live delivery (shared/dwm_hook_config.h "FALD panel file live delivery", shared/fald_panel_live.h):
// a panel-file change reaches a resident DWM hook through shared memory instead of a re-injection. Tested here, where
// it runs, without dwm.exe:
//   - ParseFaldPanelParams (the hook parses a delivered file from memory) gives params BIT-IDENTICAL to
//     LoadFaldPanelParams on the same file (the staged file at attach): every FLD version, any buffer alignment, and the
//     owner's real panel files when they are on this machine (FALD_TEST_PANEL_FILES, or found beside the checkout);
//   - the delivery block: the host's write and the DLL's header check, every header field refused when wrong, a block
//     whose payload runs past a REAL page-rounded section view refused;
//   - the DLL's panel table: a delivered file replaces the staged one (seq + 1, params bit-identical to the file);
//     a truncated / malformed / wrong-mode / wrong-header delivery is refused and the table keeps exactly what it held;
//     every generation is processed once; per position and per mode; capacity.
// The D3D side: repeated live swaps on WARP at the end of this file (the hook's layer compiled in, synthetic panels:
// each swap's output a fresh layer's, bad deliveries change nothing, memory flat); inside dwm.exe (between two real
// presents) it stays the owner's HW gate. The host-side staging decision (no re-inject after a live delivery) is in
// test_reconcile.cpp.
#include "doctest.h"
#include "../shared/fald_panel_live.h"
#include "fald_panel_legacy_loader.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <atomic>
#include <barrier>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <semaphore>
#include <string>
#include <thread>
#include <vector>

namespace {

// A new FaldPanelParams field must be added to SameBits below (and then this number updated).
static_assert(sizeof(FaldPanelParams) == 496, "FaldPanelParams changed: add the new field to SameBits");

template <typename T> bool BitsEq(const T& a, const T& b) { return std::memcmp(&a, &b, sizeof(T)) == 0; }
bool VecBitsEq(const std::vector<float>& a, const std::vector<float>& b) {
    return a.size() == b.size() && (a.empty() || std::memcmp(a.data(), b.data(), a.size() * sizeof(float)) == 0);
}

// Every field, bit for bit (floats by their bits: -0 vs 0 or two NaN payloads would differ).
bool SameBits(const FaldPanelParams& a, const FaldPanelParams& b) {
#define FLD_EQ(f) if (!BitsEq(a.f, b.f)) return false;
    FLD_EQ(cols) FLD_EQ(rows) FLD_EQ(sub) FLD_EQ(cellW) FLD_EQ(cellH) FLD_EQ(originX) FLD_EQ(originY)
    FLD_EQ(latW) FLD_EQ(latH)
    FLD_EQ(reachTrueC) FLD_EQ(reachTrueR) FLD_EQ(reachEstC) FLD_EQ(reachEstR) FLD_EQ(curveN)
    FLD_EQ(white) FLD_EQ(tmin) FLD_EQ(area0) FLD_EQ(gainMin) FLD_EQ(gainMax) FLD_EQ(driveFloor) FLD_EQ(w)
    FLD_EQ(curveLogMin) FLD_EQ(curveLogMax) FLD_EQ(estPhasePx) FLD_EQ(estPhasePy) FLD_EQ(fadeLo) FLD_EQ(fadeHi)
    FLD_EQ(gainSmoothCells) FLD_EQ(lumFadeLo) FLD_EQ(lumFadeHi) FLD_EQ(pedRGB) FLD_EQ(pedModeFile)
    FLD_EQ(chromaGain) FLD_EQ(chromaLo) FLD_EQ(chromaHi) FLD_EQ(hasPedColour) FLD_EQ(transfer) FLD_EQ(sdrGamma)
    FLD_EQ(hasTransfer) FLD_EQ(boostN) FLD_EQ(boostLo) FLD_EQ(boostVal) FLD_EQ(boostLitNits) FLD_EQ(boostLitFrac)
    FLD_EQ(boostDimNits) FLD_EQ(boostDimFrac) FLD_EQ(boostRule) FLD_EQ(boostMeanGamma) FLD_EQ(boostMeanThresh)
    FLD_EQ(hasBoost) FLD_EQ(statKind) FLD_EQ(ctxM0) FLD_EQ(ctxGLit) FLD_EQ(ctxFloor) FLD_EQ(ctxEps)
#undef FLD_EQ
    return VecBitsEq(a.curve, b.curve) && VecBitsEq(a.kTrue, b.kTrue) && VecBitsEq(a.kEst, b.kEst);
}

// The frozen pre-refactor loader (fald_panel_legacy_loader.h) predates the lattice extent (FaldPanelParams::latW / latH,
// fractional zone pitch 2026-10-19, docs/fald-fractional-pitch.md) and leaves it 0. Every other field must match bit for
// bit, and where the current parser got as far as the lattice it must hold the whole-pixel lattice's extent
// (cols * cellW x rows * cellH) — a file without the extent word is a whole-pixel lattice, exactly as before.
bool SameBitsAsLegacy(const FaldPanelParams& legacy, const FaldPanelParams& parsed) {
    if (legacy.latW != 0 || legacy.latH != 0) return false;
    if (parsed.latW != 0 || parsed.latH != 0) {
        if (parsed.latW != parsed.cols * parsed.cellW || parsed.latH != parsed.rows * parsed.cellH) return false;
    }
    FaldPanelParams q = parsed;
    q.latW = 0; q.latH = 0;
    return SameBits(legacy, q);
}

struct LiveTempFile {
    std::wstring path;
    explicit LiveTempFile(const wchar_t* name) : path(name) {}
    ~LiveTempFile() { _wremove(path.c_str()); }
};

void WriteFile(const std::wstring& path, const std::vector<char>& b) {
    std::ofstream f(path, std::ios::binary);
    f.write(b.data(), (std::streamsize)b.size());
}

std::vector<char> ReadAll(const std::wstring& path) {
    std::ifstream f(path, std::ios::binary);
    return std::vector<char>((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

// A complete panel file image of each version. 3x2 cells of 64x36 px, sub 2, reach 1/2 (true) and 1/1 (est), a
// `curveN`-entry curve, kernels with distinct values. `version` 1..4; `gamma` = an SDR (FLD3/FLD4 transfer 1) fit;
// `scale` makes two images of the same layout differ in every table entry and the white.
std::vector<char> PanelImage(int version, bool gamma = false, float scale = 1.0f, uint32_t curveN = 32) {
    const size_t words = version == 4 ? 104 : version == 3 ? 48 : version == 2 ? 40 : 32;
    std::vector<uint32_t> h(words, 0);
    auto U = [&](size_t i, uint32_t v) { h[i] = v; };
    auto F = [&](size_t i, float v) { std::memcpy(&h[i], &v, 4); };
    U(0, 0x464C4430u + (uint32_t)version);   // 'FLD1'..'FLD4'
    U(1, 3); U(2, 2); U(3, 2);               // cols, rows, sub
    U(4, 64); U(5, 36); U(6, 0); U(7, 0);    // cell w/h, origin
    U(8, 1); U(9, 2); U(10, 1); U(11, 1);    // reach true c/r, est c/r
    U(12, curveN);                           // curve_n
    F(13, 1842.0f * scale); F(14, 0.0012f); F(15, 1150.0f);
    F(16, 0.2627f); F(17, 0.678f); F(18, 0.0593f);
    F(19, 0.25f); F(20, 4.0f); F(21, 0.5f);
    F(22, -4.6f); F(23, 9.2f); F(24, -16.1f); F(25, -24.4f);
    F(26, 0.004f); F(27, 0.03f); F(28, 0.7f);            // fades, gain low-pass
    F(29, 0.5f); F(30, 5.0f);                            // pixel-luminance fade
    if (version >= 2) {
        F(32, 1.05f); F(33, 0.98f); F(34, 1.02f); U(35, 1);   // pedestal colour (sum w*m ~ 1), validated mode 1
        F(36, 1.5f); F(37, 0.2f); F(38, 2.0f);                // colour-part gain + its fade
    }
    if (version >= 3) {
        U(40, gamma ? 1u : 0u);
        F(41, gamma ? 2.31f : 0.0f);
    }
    if (version == 4) {
        U(48, 3);                                            // boost steps
        F(49, 0.35f); F(50, 0.0f); F(51, 0.011f); F(52, 0.19f);
        U(53, 1); F(54, 0.62f); F(55, 0.0693f);              // LIT-or-MEAN
        F(56, 0.0f); F(57, 1.178f); F(58, 0.102f); F(59, 1.05f); F(60, 0.35f); F(61, 1.0f);
    }
    std::vector<float> tables;
    for (uint32_t i = 0; i < curveN; i++) tables.push_back(scale * (float)i / (float)(curveN - 1));
    const size_t nTrue = 2 * 2 * (2 * 2 + 1) * (2 * 1 + 1), nEst = 2 * 2 * 3 * 3;
    for (size_t i = 0; i < nTrue; i++) tables.push_back(scale * (0.013f * (float)i + 0.001f));
    for (size_t i = 0; i < nEst; i++) tables.push_back(scale * (0.021f * (float)i + 0.002f));
    std::vector<char> b(words * 4 + tables.size() * 4);
    std::memcpy(b.data(), h.data(), words * 4);
    std::memcpy(b.data() + words * 4, tables.data(), tables.size() * 4);
    return b;
}

// The owner's real panel files, when on this machine: FALD_TEST_PANEL_FILES (';'-separated), else the DLC results
// beside this checkout or beside a sibling "DesktopLUT" checkout (a worktree next to the main one). Never required.
std::vector<std::wstring> RealPanelFiles() {
    std::vector<std::wstring> out;
    auto add = [&](const std::wstring& p) {
        if (p.empty() || GetFileAttributesW(p.c_str()) == INVALID_FILE_ATTRIBUTES) return;
        for (const auto& q : out) if (_wcsicmp(q.c_str(), p.c_str()) == 0) return;
        out.push_back(p);
    };
    wchar_t env[4096] = {};
    const DWORD envLen = GetEnvironmentVariableW(L"FALD_TEST_PANEL_FILES", env, (DWORD)(sizeof(env) / sizeof(env[0])));
    if (envLen > 0 && envLen < sizeof(env) / sizeof(env[0])) {
        std::wstring s = env;
        size_t a = 0;
        while (a <= s.size()) {
            size_t b = s.find(L';', a);
            if (b == std::wstring::npos) b = s.size();
            add(s.substr(a, b - a));
            a = b + 1;
        }
    }
    const wchar_t* rel[] = {
        L"DLC\\results\\fald_candidate_2026-10-09\\candidate_C_fade3_only.bin",
        L"DLC\\results\\fald_candidate_2026-10-09\\candidate_A.bin",
        L"DLC\\results\\fald_daily_2026-10-06\\pa32ucxr_fald_panel_boost_meanrule_blur0.7.bin",
        L"DLC\\results\\fald_daily_2026-10-06\\pa32ucxr_refit_sdr_fald_panel_blur0.7.bin",
    };
    wchar_t exe[MAX_PATH] = {};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring dir = exe;
    for (int up = 0; up < 5; up++) {
        const size_t slash = dir.find_last_of(L"\\/");
        if (slash == std::wstring::npos) break;
        dir.resize(slash);
        for (const wchar_t* r : rel) {
            add(dir + L"\\" + r);
            const size_t parent = dir.find_last_of(L"\\/");
            if (parent != std::wstring::npos) add(dir.substr(0, parent) + L"\\DesktopLUT\\" + r);
        }
    }
    return out;
}

// A delivery block for `payload` in a heap buffer (the host's section contents).
std::vector<unsigned char> Block(uint32_t gen, int left, int top, bool hdr, const std::vector<char>& payload) {
    std::vector<unsigned char> b(FaldPanelBlobBytes(payload.size()));
    REQUIRE(FaldPanelBlobWrite(b.data(), b.size(), gen, left, top, hdr, payload.data(), payload.size()));
    return b;
}

DwmHookFaldPanelBlob HeaderOf(const std::vector<unsigned char>& block) {
    DwmHookFaldPanelBlob h;
    std::memcpy(&h, block.data(), sizeof(h));
    return h;
}

// The DLL's ingest path on a block in memory (IngestDelivery minus the section): header check, payload copy, Deliver.
uint32_t Ingest(FaldPanelTable& t, const std::vector<unsigned char>& block, size_t viewBytes, uint32_t gen, int left,
                int top, bool hdr, std::string* whyOut = nullptr) {
    const char* why = nullptr;
    const DwmHookFaldPanelBlob h = HeaderOf(block);
    if (!FaldPanelBlobCheck(h, viewBytes, gen, left, top, hdr, &why)) {
        t.MarkSeen(left, top, hdr, gen, DWM_HOOK_FALD_PANEL_ACK_REFUSED);
        if (whyOut) *whyOut = why ? why : "";
        return DWM_HOOK_FALD_PANEL_ACK_REFUSED;
    }
    std::vector<unsigned char> payload(block.begin() + h.headerBytes, block.begin() + h.headerBytes + h.payloadBytes);
    std::string err;
    const uint32_t ack = t.Deliver(left, top, hdr, gen, payload.data(), payload.size(), err);
    if (whyOut) *whyOut = err;
    return ack;
}

}  // namespace

TEST_CASE("FALD live: a file parsed from memory is bit-identical to the same file loaded (every FLD version, any alignment)") {
    struct Case { int version; bool gamma; };
    const Case cases[] = { { 1, false }, { 2, false }, { 3, false }, { 3, true }, { 4, false }, { 4, true } };
    for (const Case& c : cases) {
        CAPTURE(c.version);
        CAPTURE(c.gamma);
        const std::vector<char> img = PanelImage(c.version, c.gamma);
        LiveTempFile tf(L"test_fald_live_parse.bin");
        WriteFile(tf.path, img);
        FaldPanelParams fromFile, fromMemory;
        std::string e1, e2;
        REQUIRE(LoadFaldPanelParams(tf.path, fromFile, e1));
        REQUIRE(ParseFaldPanelParams(img.data(), img.size(), fromMemory, e2));
        CHECK(SameBits(fromFile, fromMemory));
        CHECK(fromFile.transfer == (c.gamma ? FALD_TRANSFER_GAMMA : FALD_TRANSFER_PQ));
        CHECK(fromFile.hasBoost == (c.version == 4));
        // A delivery block's payload sits at any offset of a mapped view: misaligned images parse the same.
        for (size_t off = 1; off < 8; off++) {
            std::vector<char> shifted(off + img.size());
            std::memcpy(shifted.data() + off, img.data(), img.size());
            FaldPanelParams q;
            std::string e3;
            REQUIRE(ParseFaldPanelParams(shifted.data() + off, img.size(), q, e3));
            CHECK(SameBits(fromFile, q));
        }
    }
}

TEST_CASE("FALD live: memory parse refuses exactly what the loader refuses, with the loader's words") {
    const std::vector<char> img = PanelImage(4);
    FaldPanelParams p;
    std::string err;
    CHECK_FALSE(ParseFaldPanelParams(nullptr, 0, p, err));
    CHECK(err == "params file too short");
    CHECK_FALSE(ParseFaldPanelParams(img.data(), 100, p, err));
    CHECK(err == "params file too short");
    CHECK_FALSE(ParseFaldPanelParams(img.data(), 300, p, err));        // FLD4 header is 416 bytes
    CHECK(err == "params file too short");
    CHECK_FALSE(ParseFaldPanelParams(img.data(), img.size() - 4, p, err));   // truncated tables
    CHECK(err.rfind("size mismatch", 0) == 0);
    std::vector<char> bad = img;
    bad[0] = 'X';
    CHECK_FALSE(ParseFaldPanelParams(bad.data(), bad.size(), p, err));
    CHECK(err.rfind("bad magic", 0) == 0);
    // and the output is reset first, as the loader's: nothing of an earlier file survives a refusal
    REQUIRE(ParseFaldPanelParams(img.data(), img.size(), p, err));
    REQUIRE(p.hasBoost);
    CHECK_FALSE(ParseFaldPanelParams(bad.data(), bad.size(), p, err));
    CHECK_FALSE(p.hasBoost);
    CHECK(p.curve.empty());
}

TEST_CASE("FALD live: the owner's real panel files parse bit-identically from memory and through a delivery") {
    const std::vector<std::wstring> files = RealPanelFiles();
    if (files.empty()) {
        MESSAGE("no real panel file on this machine (set FALD_TEST_PANEL_FILES) - covered by the synthetic images only");
        return;
    }
    for (const std::wstring& path : files) {
        char pathBuf[MAX_PATH * 2] = {};
        WideCharToMultiByte(CP_UTF8, 0, path.c_str(), -1, pathBuf, (int)sizeof(pathBuf), nullptr, nullptr);
        const std::string pathA = pathBuf;
        CAPTURE(pathA);
        FaldPanelParams fromFile, fromMemory;
        std::string err;
        REQUIRE(LoadFaldPanelParams(path, fromFile, err));
        const std::vector<char> bytes = ReadAll(path);
        REQUIRE(ParseFaldPanelParams(bytes.data(), bytes.size(), fromMemory, err));
        CHECK(SameBits(fromFile, fromMemory));

        // Through the whole delivery: block -> header check -> payload copy -> table. The slot then holds exactly
        // what the staged file would have given the layer.
        const bool hdr = fromFile.transfer == FALD_TRANSFER_PQ;
        FaldPanelTable t;
        const std::vector<unsigned char> block = Block(7, 0, 0, hdr, bytes);
        CHECK(Ingest(t, block, block.size(), 7, 0, 0, hdr) == DWM_HOOK_FALD_PANEL_ACK_INGESTED);
        const FaldPanelSlot* s = t.Find(0, 0, hdr);
        REQUIRE(s);
        CHECK(s->present);
        CHECK(s->gen == 7u);
        CHECK(SameBits(fromFile, s->params));

        // What a delivery costs the DLL beyond the map, once per switch (never per frame): Deliver straight from the
        // section's bytes, as IngestDelivery does, switching back and forth like an A/B (the table reuses the memory of
        // the file it replaced, so after the first switches nothing is allocated). The first one is the cold cost.
        FaldPanelTable ab;
        std::string e;
        const auto c0 = std::chrono::steady_clock::now();
        REQUIRE(ab.Deliver(0, 0, hdr, 1, bytes.data(), bytes.size(), e) == DWM_HOOK_FALD_PANEL_ACK_INGESTED);
        const double coldUs = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - c0).count();
        const int reps = 40;
        const auto t0 = std::chrono::steady_clock::now();
        for (int i = 0; i < reps; i++)
            ab.Deliver(0, 0, hdr, 2 + (uint32_t)i, bytes.data(), bytes.size(), e);
        const double us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count() / reps;
        CHECK(SameBits(fromFile, ab.Find(0, 0, hdr)->params));
        MESSAGE(pathA << ": " << bytes.size() << " bytes, DLL ingest (parse from the view) first " << coldUs
                      << " us, then " << us << " us per switch");
    }
}

TEST_CASE("FALD live: the delivery block round-trips, and every wrong header field is refused") {
    const std::vector<char> img = PanelImage(4);
    const std::vector<unsigned char> block = Block(42, 3840, 0, true, img);
    REQUIRE(block.size() == sizeof(DwmHookFaldPanelBlob) + img.size());
    const DwmHookFaldPanelBlob h = HeaderOf(block);
    CHECK(h.magic == DWM_HOOK_FALD_PANEL_MAGIC);
    CHECK(h.headerBytes == sizeof(DwmHookFaldPanelBlob));
    CHECK(h.payloadBytes == img.size());
    CHECK(h.ackGen == 0u);
    CHECK(h.ackStatus == DWM_HOOK_FALD_PANEL_ACK_NONE);
    CHECK(std::memcmp(block.data() + sizeof(DwmHookFaldPanelBlob), img.data(), img.size()) == 0);   // bytes unchanged
    const char* why = nullptr;
    CHECK(FaldPanelBlobCheck(h, block.size(), 42, 3840, 0, true, &why));

    auto refused = [&](DwmHookFaldPanelBlob x, size_t view, uint32_t gen, int left, int top, bool hdr) {
        const char* w = nullptr;
        const bool ok = FaldPanelBlobCheck(x, view, gen, left, top, hdr, &w);
        return !ok && w != nullptr;
    };
    DwmHookFaldPanelBlob x = h;
    x.magic ^= 1u;
    CHECK(refused(x, block.size(), 42, 3840, 0, true));
    x = h; x.headerBytes = 44;
    CHECK(refused(x, block.size(), 42, 3840, 0, true));
    CHECK(refused(h, block.size(), 41, 3840, 0, true));           // another generation (a stale or squatted section)
    CHECK(refused(h, block.size(), 0, 3840, 0, true));            // generation 0 is never a delivery
    CHECK(refused(h, block.size(), 42, 0, 0, true));              // another monitor
    CHECK(refused(h, block.size(), 42, 3840, 1, true));
    CHECK(refused(h, block.size(), 42, 3840, 0, false));          // the other mode's file
    x = h; x.payloadBytes = 0;
    CHECK(refused(x, block.size(), 42, 3840, 0, true));
    x = h; x.payloadBytes = DWM_HOOK_FALD_PANEL_MAX_BYTES + 1u;
    CHECK(refused(x, (size_t)DWM_HOOK_FALD_PANEL_MAX_BYTES * 2, 42, 3840, 0, true));
    CHECK(refused(h, block.size() - 1, 42, 3840, 0, true));      // payload runs past the view: truncated section
    CHECK(refused(h, sizeof(DwmHookFaldPanelBlob) - 1, 42, 3840, 0, true));
    CHECK(refused(h, 0, 42, 3840, 0, true));
    // the writer refuses what the reader would
    std::vector<unsigned char> small(FaldPanelBlobBytes(img.size()) - 1);
    CHECK_FALSE(FaldPanelBlobWrite(small.data(), small.size(), 1, 0, 0, true, img.data(), img.size()));
    CHECK_FALSE(FaldPanelBlobWrite(small.data(), small.size(), 1, 0, 0, true, img.data(), 0));
}

TEST_CASE("FALD live: a real section view - page-rounded size is the bound, a section shorter than its header says is refused") {
    // The DLL maps the whole section and bounds every read by the view's size (VirtualQuery). An anonymous section
    // here: the same object type the host creates (named, Global\) without needing the global-namespace privilege.
    const std::vector<char> img = PanelImage(4, false, 1.5f, 2048);   // > one page: a one-page section cannot hold it
    const std::vector<unsigned char> block = Block(9, 0, 0, true, img);
    auto viewOf = [](size_t sectionBytes, const std::vector<unsigned char>& contents, size_t& viewBytes) -> void* {
        HANDLE s = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, (DWORD)sectionBytes, nullptr);
        if (!s) return nullptr;
        void* v = MapViewOfFile(s, FILE_MAP_WRITE, 0, 0, 0);
        CloseHandle(s);   // the view keeps the section alive (as the DLL's keeps a superseded one)
        if (!v) return nullptr;
        std::memcpy(v, contents.data(), (contents.size() < sectionBytes ? contents.size() : sectionBytes));
        MEMORY_BASIC_INFORMATION mbi = {};
        viewBytes = VirtualQuery(v, &mbi, sizeof(mbi)) ? (size_t)mbi.RegionSize : 0;
        return v;
    };
    size_t viewBytes = 0;
    void* full = viewOf(block.size(), block, viewBytes);
    REQUIRE(full);
    CHECK(viewBytes >= block.size());
    CHECK(viewBytes % 4096 == 0);
    DwmHookFaldPanelBlob h;
    std::memcpy(&h, full, sizeof(h));
    const char* why = nullptr;
    CHECK(FaldPanelBlobCheck(h, viewBytes, 9, 0, 0, true, &why));
    FaldPanelTable t;
    std::string err;
    CHECK(t.Deliver(0, 0, true, 9, (const unsigned char*)full + h.headerBytes, h.payloadBytes, err) ==
          DWM_HOOK_FALD_PANEL_ACK_INGESTED);
    FaldPanelParams ref;
    REQUIRE(ParseFaldPanelParams(img.data(), img.size(), ref, err));
    CHECK(SameBits(ref, t.Find(0, 0, true)->params));
    // the DLL's verdict goes into the same view, where the host reads it
    auto* hv = static_cast<DwmHookFaldPanelBlob*>(full);
    hv->ackStatus = DWM_HOOK_FALD_PANEL_ACK_APPLIED;
    hv->ackGen = 9;
    CHECK(static_cast<const DwmHookFaldPanelBlob*>(full)->ackGen == 9u);
    UnmapViewOfFile(full);

    // A section one page long whose header claims the whole file: the payload is past the view -> refused before any
    // byte of it is read (the host never makes one; another process could).
    size_t shortView = 0;
    void* cut = viewOf(4096, block, shortView);
    REQUIRE(cut);
    REQUIRE(img.size() > 4096);
    std::memcpy(&h, cut, sizeof(h));
    CHECK_FALSE(FaldPanelBlobCheck(h, shortView, 9, 0, 0, true, &why));
    CHECK(std::string(why) == "payload extends past the section");
    UnmapViewOfFile(cut);
}

TEST_CASE("FALD live: a delivered file replaces the staged one; a bad delivery keeps the table exactly as it was") {
    const std::vector<char> fileA = PanelImage(4, false, 1.0f), fileB = PanelImage(4, false, 1.25f);
    FaldPanelParams a, b;
    std::string err;
    REQUIRE(ParseFaldPanelParams(fileA.data(), fileA.size(), a, err));
    REQUIRE(ParseFaldPanelParams(fileB.data(), fileB.size(), b, err));
    REQUIRE_FALSE(SameBits(a, b));

    FaldPanelTable t;
    FaldPanelParams staged = a;
    REQUIRE(t.AddStaged(0, 0, true, std::move(staged)));          // attach: the staged file, generation 0
    const FaldPanelSlot* s = t.Find(0, 0, true);
    REQUIRE(s);
    CHECK(s->present);
    CHECK(s->gen == 0u);
    CHECK(s->seq == 1u);
    CHECK(SameBits(a, s->params));
    CHECK_FALSE(t.Wants(0, 0, true, 0));                            // generation 0 = the staged file: nothing to take

    // A -> B, live
    CHECK(t.Wants(0, 0, true, 1));
    const std::vector<unsigned char> blockB = Block(1, 0, 0, true, fileB);
    CHECK(Ingest(t, blockB, blockB.size(), 1, 0, 0, true) == DWM_HOOK_FALD_PANEL_ACK_INGESTED);
    CHECK(s->seq == 2u);
    CHECK(s->gen == 1u);
    CHECK(s->seenGen == 1u);
    CHECK(SameBits(b, s->params));
    CHECK_FALSE(t.Wants(0, 0, true, 1));                            // processed once: a resent config takes nothing

    auto keptB = [&](uint32_t gen) {
        CHECK(s->present);
        CHECK(s->seq == 2u);                                        // the layer is NOT rebuilt
        CHECK(s->gen == 1u);                                        // still the file of generation 1
        CHECK(s->seenGen == gen);
        CHECK(s->seenAck == DWM_HOOK_FALD_PANEL_ACK_REFUSED);
        CHECK(SameBits(b, s->params));
        CHECK_FALSE(t.Wants(0, 0, true, gen));
    };
    std::string why;
    // truncated file (an export caught half-written)
    std::vector<char> truncated(fileA.begin(), fileA.end() - 64);
    const std::vector<unsigned char> blockT = Block(2, 0, 0, true, truncated);
    CHECK(Ingest(t, blockT, blockT.size(), 2, 0, 0, true, &why) == DWM_HOOK_FALD_PANEL_ACK_REFUSED);
    CHECK(why.rfind("size mismatch", 0) == 0);
    keptB(2);
    // not a panel file at all
    std::vector<char> junk(fileA.size(), 'x');
    const std::vector<unsigned char> blockJ = Block(3, 0, 0, true, junk);
    CHECK(Ingest(t, blockJ, blockJ.size(), 3, 0, 0, true, &why) == DWM_HOOK_FALD_PANEL_ACK_REFUSED);
    keptB(3);
    // an SDR (gamma) fit delivered for HDR
    const std::vector<char> sdrFit = PanelImage(4, true);
    const std::vector<unsigned char> blockS = Block(4, 0, 0, true, sdrFit);
    CHECK(Ingest(t, blockS, blockS.size(), 4, 0, 0, true, &why) == DWM_HOOK_FALD_PANEL_ACK_REFUSED);
    keptB(4);
    // an implausible header word inside an otherwise complete file
    std::vector<char> badWord = fileA;
    const float zero = 0.0f;
    std::memcpy(badWord.data() + 13 * 4, &zero, 4);                 // white = 0
    const std::vector<unsigned char> blockW = Block(5, 0, 0, true, badWord);
    CHECK(Ingest(t, blockW, blockW.size(), 5, 0, 0, true, &why) == DWM_HOOK_FALD_PANEL_ACK_REFUSED);
    keptB(5);
    // a block whose header does not match (another generation in the section than the config named)
    const std::vector<unsigned char> blockG = Block(77, 0, 0, true, fileA);
    CHECK(Ingest(t, blockG, blockG.size(), 6, 0, 0, true, &why) == DWM_HOOK_FALD_PANEL_ACK_REFUSED);
    CHECK(why == "generation mismatch");
    keptB(6);
    // a section shorter than its header says
    const std::vector<unsigned char> blockC = Block(7, 0, 0, true, fileA);
    CHECK(Ingest(t, blockC, blockC.size() - 100, 7, 0, 0, true, &why) == DWM_HOOK_FALD_PANEL_ACK_REFUSED);
    CHECK(why == "payload extends past the section");
    keptB(7);

    // and the next good delivery is taken again
    const std::vector<unsigned char> blockA = Block(8, 0, 0, true, fileA);
    CHECK(Ingest(t, blockA, blockA.size(), 8, 0, 0, true) == DWM_HOOK_FALD_PANEL_ACK_INGESTED);
    CHECK(s->seq == 3u);
    CHECK(s->gen == 8u);
    CHECK(SameBits(a, s->params));
}

TEST_CASE("FALD live: per position and per mode - one display's delivery never touches another's file") {
    const std::vector<char> hdrA = PanelImage(4, false, 1.0f), hdrB = PanelImage(4, false, 1.3f);
    const std::vector<char> sdrA = PanelImage(4, true, 1.0f), sdrB = PanelImage(3, true, 0.9f);
    FaldPanelParams pHdrA, pHdrB, pSdrA, pSdrB;
    std::string err;
    REQUIRE(ParseFaldPanelParams(hdrA.data(), hdrA.size(), pHdrA, err));
    REQUIRE(ParseFaldPanelParams(hdrB.data(), hdrB.size(), pHdrB, err));
    REQUIRE(ParseFaldPanelParams(sdrA.data(), sdrA.size(), pSdrA, err));
    REQUIRE(ParseFaldPanelParams(sdrB.data(), sdrB.size(), pSdrB, err));

    FaldPanelTable t;
    FaldPanelParams x = pHdrA, y = pSdrA, z = pHdrA;
    REQUIRE(t.AddStaged(0, 0, true, std::move(x)));
    REQUIRE(t.AddStaged(0, 0, false, std::move(y)));
    REQUIRE(t.AddStaged(3840, 0, true, std::move(z)));

    // the PA's HDR file switches: its SDR file and the TV's HDR file stay as they were
    const std::vector<unsigned char> b1 = Block(1, 0, 0, true, hdrB);
    CHECK(Ingest(t, b1, b1.size(), 1, 0, 0, true) == DWM_HOOK_FALD_PANEL_ACK_INGESTED);
    CHECK(SameBits(pHdrB, t.Find(0, 0, true)->params));
    CHECK(SameBits(pSdrA, t.Find(0, 0, false)->params));
    CHECK(t.Find(0, 0, false)->seq == 1u);
    CHECK(SameBits(pHdrA, t.Find(3840, 0, true)->params));
    CHECK(t.Find(3840, 0, true)->seq == 1u);
    // the generation is per (position, mode): the same number for another slot is still to be taken there
    CHECK_FALSE(t.Wants(0, 0, true, 1));
    CHECK(t.Wants(0, 0, false, 1));
    CHECK(t.Wants(3840, 0, true, 1));
    // the SDR file switches while the display is in HDR (taken now, used when it is in SDR again)
    const std::vector<unsigned char> b2 = Block(2, 0, 0, false, sdrB);
    CHECK(Ingest(t, b2, b2.size(), 2, 0, 0, false) == DWM_HOOK_FALD_PANEL_ACK_INGESTED);
    CHECK(SameBits(pSdrB, t.Find(0, 0, false)->params));
    CHECK(SameBits(pHdrB, t.Find(0, 0, true)->params));
    // a block for the other mode, or the other display, is refused at the header and changes nothing anywhere
    const std::vector<unsigned char> wrongMode = Block(3, 0, 0, false, sdrA);
    CHECK(Ingest(t, wrongMode, wrongMode.size(), 3, 0, 0, true) == DWM_HOOK_FALD_PANEL_ACK_REFUSED);
    const std::vector<unsigned char> wrongPos = Block(4, 3840, 0, true, hdrB);
    CHECK(Ingest(t, wrongPos, wrongPos.size(), 4, 0, 0, true) == DWM_HOOK_FALD_PANEL_ACK_REFUSED);
    CHECK(SameBits(pHdrB, t.Find(0, 0, true)->params));
    CHECK(SameBits(pHdrA, t.Find(3840, 0, true)->params));
    // a display that had no file at attach gets its first one live
    CHECK(t.Find(-1920, 0, true) == nullptr);
    const std::vector<unsigned char> b5 = Block(5, -1920, 0, true, hdrA);
    CHECK(Ingest(t, b5, b5.size(), 5, -1920, 0, true) == DWM_HOOK_FALD_PANEL_ACK_INGESTED);
    REQUIRE(t.Find(-1920, 0, true));
    CHECK(t.Find(-1920, 0, true)->present);
    CHECK(SameBits(pHdrA, t.Find(-1920, 0, true)->params));
}

TEST_CASE("FALD live: a slot with only refused deliveries holds no file; the table never grows past its capacity") {
    FaldPanelTable t;
    CHECK_FALSE(t.AnyPresent());
    const std::vector<char> junk(512, 'j');
    const std::vector<unsigned char> b = Block(1, 0, 0, true, junk);
    CHECK(Ingest(t, b, b.size(), 1, 0, 0, true) == DWM_HOOK_FALD_PANEL_ACK_REFUSED);
    REQUIRE(t.Find(0, 0, true));
    CHECK_FALSE(t.Find(0, 0, true)->present);                      // FaldAcquire: no file -> the layer stays off
    CHECK_FALSE(t.AnyPresent());                                   // no FALD work: the direct-flip guard stays out

    const std::vector<char> img = PanelImage(4);
    for (int i = 1; i < FaldPanelTable::kCapacity; i++) {
        const std::vector<unsigned char> bi = Block(10 + (uint32_t)i, i * 100, 0, true, img);
        CHECK(Ingest(t, bi, bi.size(), 10 + (uint32_t)i, i * 100, 0, true) == DWM_HOOK_FALD_PANEL_ACK_INGESTED);
    }
    CHECK(t.Count() == FaldPanelTable::kCapacity);
    CHECK(t.AnyPresent());
    const FaldPanelSlot* first = t.Find(100, 0, true);
    const std::vector<unsigned char> over = Block(99, 99999, 0, true, img);
    std::string why;
    CHECK(Ingest(t, over, over.size(), 99, 99999, 0, true, &why) == DWM_HOOK_FALD_PANEL_ACK_REFUSED);
    CHECK(why == "no free panel slot");
    // Processed once all the same: the hook never opens, maps and refuses it again on every present (review fix)
    CHECK_FALSE(t.Wants(99999, 0, true, 99));
    CHECK(t.Wants(99999, 0, false, 99));                            // the other mode is its own pair
    CHECK(t.Wants(99999, 0, true, 100));                            // a newer generation is taken (refused again) once
    t.MarkSeen(99999, 0, true, 100, DWM_HOOK_FALD_PANEL_ACK_NONE);  // (a section that could not be opened)
    CHECK_FALSE(t.Wants(99999, 0, true, 100));
    CHECK(t.Count() == FaldPanelTable::kCapacity);
    CHECK(t.Find(99999, 0, true) == nullptr);                       // it never got a slot
    CHECK(t.Find(100, 0, true) == first);                           // slots never move (the hook holds pointers)
    t.Clear();
    CHECK(t.Count() == 0);
    CHECK_FALSE(t.AnyPresent());
}

TEST_CASE("FALD live: the wire layout - generations ride the tuning tail where _reserved was, the block is 48 bytes") {
    CHECK(sizeof(DwmHookFaldTuning) == 128);
    CHECK(offsetof(DwmHookFaldTuning, panelGen) == 96);           // words 24/25: zero from an older host
    CHECK(offsetof(DwmHookFaldTuning, refreshMs) == 92);          // the field before it did not move
    CHECK(sizeof(DwmHookSharedConfig) == 464);                     // the frozen head
    CHECK(sizeof(DwmHookSharedConfigEx) == 464 + 16 + 128 * MAX_DWM_HOOK_MONITORS);
    CHECK(sizeof(DwmHookFaldPanelBlob) == 48);
    CHECK(offsetof(DwmHookFaldPanelBlob, ackGen) == 32);
    CHECK(offsetof(DwmHookFaldPanelBlob, ackStatus) == 36);
    // a tail written by a host without the field (all reserved words zero) announces no delivery
    DwmHookFaldTuning old = {};
    FaldPanelTable t;
    CHECK_FALSE(t.Wants(0, 0, true, old.panelGen[1]));
    CHECK_FALSE(t.Wants(0, 0, false, old.panelGen[0]));
    // the section name carries the host pid and the generation (both needed by the DLL to open it)
    wchar_t name[96];
    swprintf_s(name, DWM_HOOK_FALD_PANEL_NAME_FMT, 1234ul, 56ul);
    CHECK(std::wstring(name) == L"Global\\DesktopLUT_DwmHook_FaldPanel_1234_56");
}

// ---------------------------------------------------------------------------------------------------------------------
// Review fixes (2026-10-16): the pre-refactor reference, build reverts, the table lock, the build decision, the host's
// verdict bookkeeping.
// ---------------------------------------------------------------------------------------------------------------------
namespace {

// Digest of every field (SameBits order) + the tables: a golden value recorded from the pre-refactor loader.
uint64_t ParamsDigest(const FaldPanelParams& p) {
    uint64_t h = 1469598103934665603ull;
    auto mix = [&](const void* d, size_t n) {
        const unsigned char* b = static_cast<const unsigned char*>(d);
        for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 1099511628211ull; }
    };
#define FLD_MIX(f) mix(&p.f, sizeof(p.f));
    FLD_MIX(cols) FLD_MIX(rows) FLD_MIX(sub) FLD_MIX(cellW) FLD_MIX(cellH) FLD_MIX(originX) FLD_MIX(originY)
    FLD_MIX(reachTrueC) FLD_MIX(reachTrueR) FLD_MIX(reachEstC) FLD_MIX(reachEstR) FLD_MIX(curveN)
    FLD_MIX(white) FLD_MIX(tmin) FLD_MIX(area0) FLD_MIX(gainMin) FLD_MIX(gainMax) FLD_MIX(driveFloor) FLD_MIX(w)
    FLD_MIX(curveLogMin) FLD_MIX(curveLogMax) FLD_MIX(estPhasePx) FLD_MIX(estPhasePy) FLD_MIX(fadeLo) FLD_MIX(fadeHi)
    FLD_MIX(gainSmoothCells) FLD_MIX(lumFadeLo) FLD_MIX(lumFadeHi) FLD_MIX(pedRGB) FLD_MIX(pedModeFile)
    FLD_MIX(chromaGain) FLD_MIX(chromaLo) FLD_MIX(chromaHi) FLD_MIX(hasPedColour) FLD_MIX(transfer) FLD_MIX(sdrGamma)
    FLD_MIX(hasTransfer) FLD_MIX(boostN) FLD_MIX(boostLo) FLD_MIX(boostVal) FLD_MIX(boostLitNits) FLD_MIX(boostLitFrac)
    FLD_MIX(boostDimNits) FLD_MIX(boostDimFrac) FLD_MIX(boostRule) FLD_MIX(boostMeanGamma) FLD_MIX(boostMeanThresh)
    FLD_MIX(hasBoost)
#undef FLD_MIX
    if (!p.curve.empty()) mix(p.curve.data(), p.curve.size() * 4);
    if (!p.kTrue.empty()) mix(p.kTrue.data(), p.kTrue.size() * 4);
    if (!p.kEst.empty()) mix(p.kEst.data(), p.kEst.size() * 4);
    return h;
}

std::wstring FileNameOf(const std::wstring& path) {
    const size_t s = path.find_last_of(L"\\/");
    return s == std::wstring::npos ? path : path.substr(s + 1);
}

}  // namespace

TEST_CASE("FALD live: the parser matches the PRE-refactor loader (main e30d567, frozen copy) bit for bit") {
    // Accepted images of every version, and refusals: same verdict, same words, the same `out` left behind.
    std::vector<std::vector<char>> images;
    for (int v = 1; v <= 4; v++) images.push_back(PanelImage(v));
    images.push_back(PanelImage(3, true));
    images.push_back(PanelImage(4, true, 1.7f, 700));
    {
        std::vector<char> bad = PanelImage(4); bad.resize(bad.size() - 4); images.push_back(bad);   // size mismatch
    }
    {
        std::vector<char> bad = PanelImage(4); const float z = 0.0f; std::memcpy(bad.data() + 13 * 4, &z, 4);
        images.push_back(bad);                                                                      // implausible header
    }
    {
        std::vector<char> bad = PanelImage(2); const float lo = 6.0f; std::memcpy(bad.data() + 29 * 4, &lo, 4);
        images.push_back(bad);                                                                      // lum fade words
    }
    {
        std::vector<char> bad = PanelImage(4); const uint32_t steps = 30; std::memcpy(bad.data() + 48 * 4, &steps, 4);
        images.push_back(bad);                                                                      // boost step count
    }
    {
        std::vector<char> bad = PanelImage(3, true); const float g = 9.0f; std::memcpy(bad.data() + 41 * 4, &g, 4);
        images.push_back(bad);                                                                      // sdr gamma word
    }
    images.push_back(std::vector<char>(100, 'x'));                                                  // too short
    images.push_back(std::vector<char>(4096, 'x'));                                                 // bad magic
    int i = 0;
    for (const std::vector<char>& img : images) {
        CAPTURE(i);
        LiveTempFile tf(L"test_fald_live_legacy.bin");
        WriteFile(tf.path, img);
        FaldPanelParams legacy, parsed;
        std::string e1, e2;
        const bool ok1 = fald_legacy::LegacyLoadFaldPanelParams(tf.path, legacy, e1);
        const bool ok2 = ParseFaldPanelParams(img.data(), img.size(), parsed, e2);
        CHECK(ok1 == ok2);
        // The frozen e30d567 copy predates FLD5, so its bad-magic message stops at FLD4.
        if (e1 == "bad magic (expected FLD1, FLD2, FLD3 or FLD4)")
            CHECK(e2 == "bad magic (expected FLD1, FLD2, FLD3, FLD4 or FLD5)");
        else
            CHECK(e1 == e2);
        CHECK(SameBitsAsLegacy(legacy, parsed));
        i++;
    }
}

TEST_CASE("FALD live: the owner's real panel files - the parser gives what the pre-refactor loader gave (golden digests)") {
    // Recorded 2026-10-16 with the frozen e30d567 loader (fald_panel_legacy_loader.h) on the owner's files.
    struct Golden { const wchar_t* name; uint64_t digest; };
    const Golden golden[] = {
        { L"candidate_C_fade3_only.bin", 15198191955005425082ull },
        { L"candidate_A.bin", 8929939367594176627ull },
        { L"pa32ucxr_fald_panel_boost_meanrule_blur0.7.bin", 1396627848392130778ull },
        { L"pa32ucxr_refit_sdr_fald_panel_blur0.7.bin", 13859748343925715473ull },
    };
    const std::vector<std::wstring> files = RealPanelFiles();
    if (files.empty()) {
        MESSAGE("no real panel file on this machine (set FALD_TEST_PANEL_FILES) - covered by the synthetic images only");
        return;
    }
    for (const std::wstring& path : files) {
        char pathBuf[MAX_PATH * 2] = {};
        WideCharToMultiByte(CP_UTF8, 0, path.c_str(), -1, pathBuf, (int)sizeof(pathBuf), nullptr, nullptr);
        CAPTURE(std::string(pathBuf));
        FaldPanelParams legacy, parsed;
        std::string err;
        REQUIRE(fald_legacy::LegacyLoadFaldPanelParams(path, legacy, err));
        const std::vector<char> bytes = ReadAll(path);
        REQUIRE(ParseFaldPanelParams(bytes.data(), bytes.size(), parsed, err));
        CHECK(SameBitsAsLegacy(legacy, parsed));
        CHECK_FALSE(FaldLatticeFractional(parsed));                         // every existing file: whole-pixel cells
        const uint64_t d = ParamsDigest(legacy);
        for (const Golden& g : golden) {
            if (FileNameOf(path) != g.name) continue;
            CHECK(d == g.digest);
        }
    }
}

TEST_CASE("FALD live: a delivered file the layer cannot build goes back to the last one it built (RevertBuild / Commit)") {
    std::vector<FaldPanelParams> f;
    std::vector<std::vector<char>> img;
    for (int k = 0; k < 6; k++) {
        img.push_back(PanelImage(4, false, 1.0f + 0.1f * (float)k));
        FaldPanelParams p;
        std::string e;
        REQUIRE(ParseFaldPanelParams(img.back().data(), img.back().size(), p, e));
        f.push_back(p);
    }
    FaldPanelTable t;
    FaldPanelParams a = f[0];
    REQUIRE(t.AddStaged(0, 0, true, std::move(a)));              // A staged, seq 1
    std::string e;
    uint32_t seq = 0;
    const FaldPanelSlot* s = t.Find(0, 0, true);
    // B delivered, not buildable -> back to A (seq moves on: the running entry is re-marked as built from it)
    REQUIRE(t.Deliver(0, 0, true, 1, img[1].data(), img[1].size(), e) == DWM_HOOK_FALD_PANEL_ACK_INGESTED);
    CHECK(s->hasPrev);
    CHECK(t.RevertBuild(0, 0, true, &seq));
    CHECK(seq == 3u);
    CHECK(s->seq == 3u);
    CHECK(s->gen == 0u);                                           // the staged file again
    CHECK(s->present);
    CHECK(SameBits(f[0], s->params));
    CHECK_FALSE(s->hasPrev);
    CHECK_FALSE(t.RevertBuild(0, 0, true, &seq));                   // nothing more to go back to: the staged file stays
    // B delivered and built (Commit) -> C delivered, not buildable -> back to B
    REQUIRE(t.Deliver(0, 0, true, 2, img[1].data(), img[1].size(), e) == DWM_HOOK_FALD_PANEL_ACK_INGESTED);
    t.Commit(0, 0, true);
    CHECK_FALSE(s->hasPrev);
    REQUIRE(t.Deliver(0, 0, true, 3, img[2].data(), img[2].size(), e) == DWM_HOOK_FALD_PANEL_ACK_INGESTED);
    CHECK(t.RevertBuild(0, 0, true, &seq));
    CHECK(SameBits(f[1], s->params));
    CHECK(s->gen == 2u);
    // D and E delivered while the layer was not running (never built): a failed E goes back to B, the last BUILT one
    REQUIRE(t.Deliver(0, 0, true, 4, img[3].data(), img[3].size(), e) == DWM_HOOK_FALD_PANEL_ACK_INGESTED);
    REQUIRE(t.Deliver(0, 0, true, 5, img[4].data(), img[4].size(), e) == DWM_HOOK_FALD_PANEL_ACK_INGESTED);
    CHECK(SameBits(f[4], s->params));
    CHECK(t.RevertBuild(0, 0, true, &seq));
    CHECK(SameBits(f[1], s->params));
    CHECK(s->gen == 2u);
    // a refused delivery between them changes nothing to revert to
    REQUIRE(t.Deliver(0, 0, true, 6, img[5].data(), img[5].size(), e) == DWM_HOOK_FALD_PANEL_ACK_INGESTED);
    std::vector<char> junk(512, 'q');
    CHECK(t.Deliver(0, 0, true, 7, junk.data(), junk.size(), e) == DWM_HOOK_FALD_PANEL_ACK_REFUSED);
    CHECK(SameBits(f[5], s->params));
    CHECK(t.RevertBuild(0, 0, true, &seq));
    CHECK(SameBits(f[1], s->params));
    // the first file of a slot that had none goes back to none: no file, the layer stays off
    REQUIRE(t.Deliver(3840, 0, true, 8, img[0].data(), img[0].size(), e) == DWM_HOOK_FALD_PANEL_ACK_INGESTED);
    REQUIRE(t.Find(3840, 0, true)->present);
    CHECK(t.RevertBuild(3840, 0, true, &seq));
    CHECK_FALSE(t.Find(3840, 0, true)->present);
    CHECK(t.Find(3840, 0, true)->params.curve.empty());
}

TEST_CASE("FALD live: two monitors never share parse memory; the table lock serialises present threads (stress)") {
    const std::vector<char> fileA = PanelImage(4, false, 1.0f), fileB = PanelImage(4, false, 1.4f);
    FaldPanelParams a, b;
    std::string e;
    REQUIRE(ParseFaldPanelParams(fileA.data(), fileA.size(), a, e));
    REQUIRE(ParseFaldPanelParams(fileB.data(), fileB.size(), b, e));

    // Per slot: interleaved deliveries to two displays keep each display's own file and own buffers.
    {
        FaldPanelTable t;
        for (uint32_t g = 1; g <= 6; g++) {
            const std::vector<char>& f1 = (g & 1) ? fileA : fileB;
            const std::vector<char>& f2 = (g & 1) ? fileB : fileA;
            REQUIRE(t.Deliver(0, 0, true, g, f1.data(), f1.size(), e) == DWM_HOOK_FALD_PANEL_ACK_INGESTED);
            REQUIRE(t.Deliver(3840, 0, true, g, f2.data(), f2.size(), e) == DWM_HOOK_FALD_PANEL_ACK_INGESTED);
            t.Commit(0, 0, true);
            if (g % 3) t.Commit(3840, 0, true);
            const FaldPanelSlot* s1 = t.Find(0, 0, true);
            const FaldPanelSlot* s2 = t.Find(3840, 0, true);
            CHECK(SameBits((g & 1) ? a : b, s1->params));
            CHECK(SameBits((g & 1) ? b : a, s2->params));
            CHECK(s1->params.kTrue.data() != s2->params.kTrue.data());
            if (!s1->spare.kTrue.empty() && !s2->spare.kTrue.empty())
                CHECK(s1->spare.kTrue.data() != s2->spare.kTrue.data());
        }
    }

    // Threads: each one delivers to its own display under the lock (spinning on TryLock — a present thread would skip
    // instead), a reader reads every slot's file under the lock. Any unserialised table write corrupts the heap here.
    FaldPanelTable t;
    FaldPanelLock lock;
    const int kThreads = 6, kRounds = 120;
    std::atomic<int> skipped{ 0 };
    std::atomic<bool> stop{ false };
    std::atomic<int> badReads{ 0 };
    std::vector<std::thread> threads;
    for (int k = 0; k < kThreads; k++) {
        threads.emplace_back([&, k]() {
            std::string err;
            for (int r = 1; r <= kRounds; r++) {
                const std::vector<char>& f = (r & 1) ? fileA : fileB;
                for (;;) {
                    FaldPanelLockGuard g(lock);
                    if (!g.owned()) { skipped++; std::this_thread::yield(); continue; }
                    t.Deliver(k * 1000, 0, (r % 4) < 2, (uint32_t)r, f.data(), f.size(), err);
                    if (r % 3 == 0) t.Commit(k * 1000, 0, (r % 4) < 2);
                    else if (r % 5 == 0) t.RevertBuild(k * 1000, 0, (r % 4) < 2, nullptr);
                    break;
                }
            }
        });
    }
    std::thread reader([&]() {
        while (!stop.load()) {
            FaldPanelLockGuard g(lock);
            if (!g.owned()) { std::this_thread::yield(); continue; }
            for (int i = 0; i < t.Count(); i++) {
                const FaldPanelSlot& s = t.At(i);
                if (!s.present) continue;
                if (!SameBits(a, s.params) && !SameBits(b, s.params)) badReads++;
            }
        }
    });
    for (auto& th : threads) th.join();
    stop = true;
    reader.join();
    CHECK(badReads.load() == 0);
    CHECK(t.Count() == 2 * kThreads);
    for (int k = 0; k < kThreads; k++)
        for (bool hdr : { true, false }) {
            const FaldPanelSlot* s = t.Find(k * 1000, 0, hdr);
            REQUIRE(s);
            if (s->present) CHECK((SameBits(a, s->params) || SameBits(b, s->params)));
        }
    MESSAGE("lock busy " << skipped.load() << " times (each a skipped present in the hook)");
}

TEST_CASE("FALD live: the layer's build decision (FaldAcquire's latch rules)") {
    FaldPanelSlot slot;
    slot.present = true;
    slot.seq = 4;
    FaldLayerBuildState none;
    CHECK(FaldLayerDecide(none, false, &slot) == FaldLayerAction::Build);     // first sight
    CHECK(FaldLayerDecide(none, false, nullptr) == FaldLayerAction::Off);     // no file
    FaldPanelSlot refusedOnly;                                                // only refused deliveries: no file
    CHECK(FaldLayerDecide(none, false, &refusedOnly) == FaldLayerAction::Off);

    FaldLayerBuildState run;
    run.valid = true; run.panelSeq = 4;
    CHECK(FaldLayerDecide(run, true, &slot) == FaldLayerAction::Run);
    CHECK(FaldLayerDecide(run, false, &slot) == FaldLayerAction::Build);      // a resize rebuilds
    CHECK(FaldLayerDecide(run, true, nullptr) == FaldLayerAction::Run);       // (no slot: keeps running)
    slot.seq = 5;                                                             // a delivery
    CHECK(FaldLayerDecide(run, true, &slot) == FaldLayerAction::Swap);
    run.refusedSeq = 5;                                                       // that swap failed: not retried
    CHECK(FaldLayerDecide(run, true, &slot) == FaldLayerAction::Run);
    slot.seq = 6;                                                             // a newer file: tried
    CHECK(FaldLayerDecide(run, true, &slot) == FaldLayerAction::Swap);

    FaldLayerBuildState failed;
    failed.failed = true; failed.failedSeq = 6;
    CHECK(FaldLayerDecide(failed, true, &slot) == FaldLayerAction::Off);      // latched for this file
    CHECK(FaldLayerDecide(failed, false, &slot) == FaldLayerAction::Build);   // a resize clears it
    slot.seq = 7;                                                             // a newer (or reverted) file
    CHECK(FaldLayerDecide(failed, true, &slot) == FaldLayerAction::Build);

    // The sequences FaldAcquire runs, against a real table.
    const std::vector<char> fa = PanelImage(4, false, 1.0f), fb = PanelImage(4, false, 1.2f), fc = PanelImage(4, false, 1.3f);
    FaldPanelParams pa;
    std::string e;
    REQUIRE(ParseFaldPanelParams(fa.data(), fa.size(), pa, e));
    FaldPanelTable t;
    REQUIRE(t.AddStaged(0, 0, true, std::move(pa)));
    FaldLayerBuildState m;
    REQUIRE(FaldLayerDecide(m, false, t.Find(0, 0, true)) == FaldLayerAction::Build);
    m.valid = true; m.panelSeq = t.Find(0, 0, true)->seq; t.Commit(0, 0, true);          // built
    REQUIRE(t.Deliver(0, 0, true, 1, fb.data(), fb.size(), e) == DWM_HOOK_FALD_PANEL_ACK_INGESTED);
    REQUIRE(FaldLayerDecide(m, true, t.Find(0, 0, true)) == FaldLayerAction::Swap);
    m.refusedSeq = t.Find(0, 0, true)->seq;                                                // the swap failed ...
    uint32_t seq = 0;
    REQUIRE(t.RevertBuild(0, 0, true, &seq));                                              // ... the slot goes back
    m.panelSeq = seq;
    CHECK(FaldLayerDecide(m, true, t.Find(0, 0, true)) == FaldLayerAction::Run);         // and the entry runs A
    REQUIRE(t.Deliver(0, 0, true, 2, fc.data(), fc.size(), e) == DWM_HOOK_FALD_PANEL_ACK_INGESTED);
    REQUIRE(FaldLayerDecide(m, true, t.Find(0, 0, true)) == FaldLayerAction::Swap);
    m.panelSeq = t.Find(0, 0, true)->seq; t.Commit(0, 0, true);                          // this one built
    CHECK(FaldLayerDecide(m, true, t.Find(0, 0, true)) == FaldLayerAction::Run);
    // A fresh build of a delivered file fails (the entry was released): latched for it, the slot goes back, and the
    // previous file is built on the next present.
    FaldLayerBuildState fresh;
    REQUIRE(t.Deliver(0, 0, true, 3, fb.data(), fb.size(), e) == DWM_HOOK_FALD_PANEL_ACK_INGESTED);
    REQUIRE(FaldLayerDecide(fresh, true, t.Find(0, 0, true)) == FaldLayerAction::Build);
    fresh.failed = true; fresh.failedSeq = t.Find(0, 0, true)->seq;
    REQUIRE(t.RevertBuild(0, 0, true, nullptr));
    CHECK(FaldLayerDecide(fresh, true, t.Find(0, 0, true)) == FaldLayerAction::Build);
    // ... and a staged file that cannot be built stays latched off (nothing to go back to)
    FaldLayerBuildState staged;
    FaldPanelTable t2;
    FaldPanelParams pa2;
    REQUIRE(ParseFaldPanelParams(fa.data(), fa.size(), pa2, e));
    REQUIRE(t2.AddStaged(0, 0, true, std::move(pa2)));
    staged.failed = true; staged.failedSeq = t2.Find(0, 0, true)->seq;
    CHECK_FALSE(t2.RevertBuild(0, 0, true, nullptr));
    CHECK(FaldLayerDecide(staged, true, t2.Find(0, 0, true)) == FaldLayerAction::Off);
}

TEST_CASE("FALD live: the DLL answers only in the section of the file a slot holds") {
    CHECK_FALSE(FaldPanelAckApplies(0, 0));      // a staged file has no section
    CHECK_FALSE(FaldPanelAckApplies(0, 7));
    CHECK(FaldPanelAckApplies(7, 7));
    CHECK_FALSE(FaldPanelAckApplies(7, 8));      // a refused later delivery never replaced the kept section
    CHECK(FaldPanelKeepsView(DWM_HOOK_FALD_PANEL_ACK_INGESTED));
    CHECK_FALSE(FaldPanelKeepsView(DWM_HOOK_FALD_PANEL_ACK_REFUSED));
    CHECK_FALSE(FaldPanelKeepsView(DWM_HOOK_FALD_PANEL_ACK_NONE));
}

TEST_CASE("FALD live: the host follows the hook's verdicts (held vs sent) and falls back once per failed file") {
    const unsigned ticks = 3;
    FaldPanelTrack t;
    t.Stage(L"A.bin");
    CHECK(t.heldPath == L"A.bin");
    CHECK(t.gen == 0u);
    CHECK(FaldPanelTrackStep(t, 0, 0, true, ticks) == FaldPanelStep::None);      // nothing sent: nothing to wait for

    // no answer: counted only on due ticks; the third one gives up — the hook keeps A
    t.Sent(L"B.bin", 5);
    CHECK(FaldPanelTrackStep(t, 0, DWM_HOOK_FALD_PANEL_ACK_NONE, false, ticks) == FaldPanelStep::None);
    CHECK(FaldPanelTrackStep(t, 0, DWM_HOOK_FALD_PANEL_ACK_NONE, true, ticks) == FaldPanelStep::None);
    CHECK(FaldPanelTrackStep(t, 4, DWM_HOOK_FALD_PANEL_ACK_APPLIED, true, ticks) == FaldPanelStep::None);   // old gen
    CHECK(FaldPanelTrackStep(t, 0, DWM_HOOK_FALD_PANEL_ACK_NONE, true, ticks) == FaldPanelStep::Failed);
    CHECK(t.verdict == FALD_PANEL_VERDICT_NO_ACK);
    CHECK(t.heldPath == L"A.bin");
    CHECK(t.final);
    CHECK(FaldPanelTrackStep(t, 5, DWM_HOOK_FALD_PANEL_ACK_APPLIED, true, ticks) == FaldPanelStep::None);   // decided

    // held, then built
    t.Sent(L"C.bin", 6);
    CHECK(FaldPanelTrackStep(t, 6, DWM_HOOK_FALD_PANEL_ACK_INGESTED, false, ticks) == FaldPanelStep::Ingested);
    CHECK(t.heldPath == L"C.bin");
    CHECK_FALSE(t.final);
    CHECK(FaldPanelTrackStep(t, 6, DWM_HOOK_FALD_PANEL_ACK_INGESTED, true, ticks) == FaldPanelStep::None);   // once
    CHECK(FaldPanelTrackStep(t, 6, DWM_HOOK_FALD_PANEL_ACK_APPLIED, false, ticks) == FaldPanelStep::Applied);
    CHECK(t.basePath == L"C.bin");
    CHECK(t.final);

    // refused: the hook keeps C
    t.Sent(L"D.bin", 7);
    CHECK(FaldPanelTrackStep(t, 7, DWM_HOOK_FALD_PANEL_ACK_REFUSED, false, ticks) == FaldPanelStep::Failed);
    CHECK(t.heldPath == L"C.bin");

    // held, then the build failed: the DLL went back to the last built file (C), not to D
    t.Sent(L"D.bin", 8);
    t.Sent(L"E.bin", 9);                                                           // D superseded before any answer
    CHECK(FaldPanelTrackStep(t, 9, DWM_HOOK_FALD_PANEL_ACK_INGESTED, false, ticks) == FaldPanelStep::Ingested);
    CHECK(t.heldPath == L"E.bin");
    CHECK(FaldPanelTrackStep(t, 9, DWM_HOOK_FALD_PANEL_ACK_BUILD_FAILED, false, ticks) == FaldPanelStep::Failed);
    CHECK(t.heldPath == L"C.bin");
    CHECK(t.verdict == DWM_HOOK_FALD_PANEL_ACK_BUILD_FAILED);

    // an injection starts everything over from the staged file
    t.Stage(L"E.bin");
    CHECK(t.heldPath == L"E.bin");
    CHECK(t.basePath == L"E.bin");
    CHECK(t.gen == 0u);

    // one fallback re-injection per failed file stamp — a file that fails again after it must not loop
    FaldPanelFallbackGuard guard;
    CHECK(guard.Allow(0, 0, true, L"E.bin", 576416, 1000));
    CHECK_FALSE(guard.Allow(0, 0, true, L"E.bin", 576416, 1000));
    CHECK(guard.Allow(0, 0, true, L"E.bin", 576416, 1001));     // re-exported: a new stamp may fall back once more
    CHECK(guard.Allow(0, 0, false, L"E.bin", 576416, 1000));    // the other mode
    CHECK(guard.Allow(3840, 0, true, L"E.bin", 576416, 1000));  // another display
    CHECK(guard.Count() == 4u);
}

TEST_CASE("FALD live: the content hash tells a touched file from a re-exported one") {
    const std::vector<char> a = PanelImage(4, false, 1.0f);
    std::vector<char> b = a;
    CHECK(FaldPanelContentHash(a.data(), a.size()) == FaldPanelContentHash(b.data(), b.size()));
    b[b.size() / 2] ^= 1;
    CHECK(FaldPanelContentHash(a.data(), a.size()) != FaldPanelContentHash(b.data(), b.size()));
    CHECK(FaldPanelContentHash(a.data(), a.size() - 1) != FaldPanelContentHash(a.data(), a.size()));
}

TEST_CASE("FALD live: a held-but-idle delivery never asks for a composition; an unanswered one only while a present is due") {
    // CheckDwmHookFaldPanelVerdicts' order on every reading: FaldPanelTrackStep, then (no step) the recompose question.
    const unsigned ticks = 3;
    auto tick = [&](FaldPanelTrack& t, uint32_t ackGen, uint32_t ackStatus, bool watchdogTick, bool due, bool attached,
                    int& asks) {
        const FaldPanelStep step = FaldPanelTrackStep(t, ackGen, ackStatus, watchdogTick && due && attached, ticks);
        if (step == FaldPanelStep::None && FaldPanelTrackWantsRecompose(t, watchdogTick, due, attached)) asks++;
        return step;
    };
    FaldPanelTrack t;
    t.Stage(L"A.bin");
    int asks = 0;
    tick(t, 0, DWM_HOOK_FALD_PANEL_ACK_NONE, true, true, true, asks);
    CHECK(asks == 0);                                                       // nothing sent

    // An HDR file set while the display is in SDR, or the layer off, or twin routing not trusted: the DLL takes it on
    // any present of that display and answers INGESTED. From then on no tick ever asks for a composition (each ask is
    // a full-screen topmost window: it would drop G-Sync every 5 s), however long the file stays idle.
    t.Sent(L"B_hdr.bin", 3);
    CHECK(FaldPanelTrackWantsRecompose(t, true, true, true));               // unanswered, due: one composition helps
    CHECK_FALSE(FaldPanelTrackWantsRecompose(t, false, true, true));        // the 200 ms verdict poll never asks
    CHECK_FALSE(FaldPanelTrackWantsRecompose(t, true, false, true));        // display off / occluded
    CHECK_FALSE(FaldPanelTrackWantsRecompose(t, true, true, false));        // not attached
    REQUIRE(tick(t, 3, DWM_HOOK_FALD_PANEL_ACK_INGESTED, true, true, true, asks) == FaldPanelStep::Ingested);
    for (int k = 0; k < 200; k++) {
        CHECK(tick(t, 3, DWM_HOOK_FALD_PANEL_ACK_INGESTED, true, true, true, asks) == FaldPanelStep::None);
        CHECK_FALSE(FaldPanelTrackWantsRecompose(t, true, true, true));
    }
    CHECK(asks == 0);
    CHECK_FALSE(t.final);                                                   // its build verdict comes when the layer runs
    CHECK(FaldPanelTrackPublishedGen(t) == 3u);
    CHECK(tick(t, 3, DWM_HOOK_FALD_PANEL_ACK_APPLIED, true, true, true, asks) == FaldPanelStep::Applied);

    // Unanswered while no present is due (display off, or detached): never asks, never times out.
    t.Sent(L"C.bin", 4);
    for (int k = 0; k < 50; k++) {
        CHECK(tick(t, 0, DWM_HOOK_FALD_PANEL_ACK_NONE, true, false, true, asks) == FaldPanelStep::None);
        CHECK(tick(t, 0, DWM_HOOK_FALD_PANEL_ACK_NONE, true, true, false, asks) == FaldPanelStep::None);
        CHECK(tick(t, 0, DWM_HOOK_FALD_PANEL_ACK_NONE, false, true, true, asks) == FaldPanelStep::None);
    }
    CHECK(asks == 0);
    CHECK_FALSE(t.final);

    // Unanswered while presents are due: a bounded number of compositions, then no_ack withdraws the generation (the
    // config publishes 0 for it from then on: a late ingest cannot leave the hook on a file the host says it lacks).
    for (int k = 0; k < 10; k++) tick(t, 0, DWM_HOOK_FALD_PANEL_ACK_NONE, true, true, true, asks);
    CHECK(asks == (int)ticks - 1);
    CHECK(t.verdict == FALD_PANEL_VERDICT_NO_ACK);
    CHECK(t.final);
    CHECK(FaldPanelTrackPublishedGen(t) == 0u);
    CHECK_FALSE(FaldPanelTrackWantsRecompose(t, true, true, true));
    // the next delivery is published again
    t.Sent(L"D.bin", 5);
    CHECK(FaldPanelTrackPublishedGen(t) == 5u);
}

TEST_CASE("FALD live: the entry gate - a rebuild never runs under a borrow, a borrow never takes a claimed entry") {
    FaldEntryGate g;
    // a present borrows; a rebuild (swap / build / stale mark / release) is refused while it does, and nobody waits
    REQUIRE(g.TryBorrow());
    CHECK(g.Borrowed());
    CHECK_FALSE(g.TryBeginRebuild());
    CHECK_FALSE(g.rebuilding.load());                 // a refused claim leaves no trace
    REQUIRE(g.TryBorrow());                           // two twin contexts may borrow together
    g.Return();
    CHECK_FALSE(g.TryBeginRebuild());                 // one still borrows
    g.Return();
    CHECK_FALSE(g.Borrowed());
    // the rebuild claims it: a borrow backs off (the present runs without the layer), a second claim is refused
    REQUIRE(g.TryBeginRebuild());
    CHECK_FALSE(g.TryBorrow());
    CHECK_FALSE(g.Borrowed());                        // a backed-off borrow leaves no trace either
    CHECK_FALSE(g.TryBeginRebuild());                 // (a release on its timeout path vs a lock holder)
    g.EndRebuild();
    CHECK(g.TryBorrow());
    g.Return();
    // a new entry is claimed before anyone can see it, whatever its index held before
    g.borrows.store(3);                               // a stale count from an entry left behind at release
    g.ClaimNew();
    CHECK_FALSE(g.Borrowed());
    CHECK_FALSE(g.TryBorrow());
    g.EndRebuild();
    CHECK(g.TryBorrow());
    g.Return();
}

TEST_CASE("FALD live: the entry gate under threads - no borrower ever sees an entry rebuilt or freed under it") {
    // Borrowers stand for the presents of twin contexts (FaldUpdateClean / FaldRun on the entry), the rebuilder for the
    // lock holder's swap / build / release: it replaces the entry's resources — a new generation, the entry torn while
    // it works (standing for the freed COM resources: a violation is counted instead of crashing the test). Both sides
    // also watch each other: a borrower must see one whole generation for all of its use, a rebuilder no borrower inside.
    //
    // The gate never waits, so it promises no progress to a claim that keeps meeting borrows — it is refused, and the
    // hook redoes the work at a later present. A test that waits a wall-clock time for claims to land therefore starves
    // when the borrowers always hold one (on 2 CPUs: every run). Here nothing waits on time and no check depends on how
    // the threads are scheduled: a fixed number of frames, and in each frame
    //   - forced, in this order by semaphores: a claim while a borrow is held (refused, leaves no trace); once every
    //     present of the frame is over, a claim (lands); while it is held and the entry torn, a borrow (backs off,
    //     leaves no trace);
    //   - free, around those: each borrower makes kPresents presents and the rebuilder up to kFreeClaims claims while
    //     they run, racing. How they fall is reported, not checked: any outcome is legal, only a violation is not. This
    //     is the part that catches a side that looks before it announces, which only threads running at the same time
    //     show; when the scheduler runs them one after another it races nothing (free rebuilds 0, deferred 0).
    constexpr int kBorrowers = 4, kFrames = 2000, kPresents = 3, kFreeClaims = 16, kUse = 64;
    struct Entry { std::atomic<uint32_t> gen{ 0 }; std::atomic<bool> torn{ false }; } entry;
    FaldEntryGate gate;
    std::atomic<int> inside{ 0 };                       // borrowers between a granted borrow and its return
    std::atomic<int> violations{ 0 }, traces{ 0 };      // a refused borrow / claim must leave the gate as it was
    std::atomic<int> heldBorrows{ 0 }, refusedClaims{ 0 }, landedClaims{ 0 }, refusedBorrows{ 0 };   // forced
    std::atomic<int> borrows{ 0 }, backedOff{ 0 }, rebuilds{ 0 }, deferred{ 0 };                    // free
    std::atomic<int> presentsDone{ 0 };
    std::barrier frameStart(kBorrowers + 1);
    std::binary_semaphore held{ 0 }, probed{ 0 }, claimed{ 0 }, tried{ 0 };

    auto check = [&](uint32_t gen) {                    // inside a borrow
        if (entry.torn.load() || entry.gen.load() != gen) violations++;
    };
    auto present = [&]() {                              // a present's worth of use of a borrowed entry
        inside.fetch_add(1);
        const uint32_t gen = entry.gen.load();
        for (int r = 0; r < kUse; r++) check(gen);
        inside.fetch_sub(1);
    };
    auto tear = [&]() {                                 // under a claim: the swap releases the old resources ...
        if (inside.load() != 0) violations++;
        entry.torn.store(true);
    };
    auto finish = [&]() {                               // ... and the entry holds new ones
        for (int r = 0; r < kUse; r++)
            if (inside.load() != 0) violations++;
        entry.gen.fetch_add(1);
        entry.torn.store(false);
        if (inside.load() != 0) violations++;
    };

    std::vector<std::thread> borrowers;
    for (int k = 0; k < kBorrowers; k++) {
        borrowers.emplace_back([&, k]() {
            for (int f = 0; f < kFrames; f++) {
                frameStart.arrive_and_wait();
                const bool forced = f % kBorrowers == k;   // this frame's forced borrower
                if (forced) {
                    // Nothing claims before `held` (the rebuilder waits for it): the borrow is granted, and held
                    // across the rebuilder's claim.
                    if (gate.TryBorrow()) {
                        heldBorrows++;
                        inside.fetch_add(1);
                        const uint32_t gen = entry.gen.load();
                        check(gen);
                        held.release();
                        probed.acquire();
                        for (int r = 0; r < kUse; r++) check(gen);
                        inside.fetch_sub(1);
                        gate.Return();
                    } else {
                        held.release();
                        probed.acquire();
                    }
                }
                for (int p = 0; p < kPresents; p++) {
                    if (!gate.TryBorrow()) { backedOff++; continue; }   // the present runs without the layer
                    present();
                    gate.Return();
                    borrows++;
                }
                presentsDone.fetch_add(1);
                presentsDone.notify_all();
                if (forced) {
                    claimed.acquire();                     // a claim is held, the entry torn
                    if (!gate.TryBorrow()) refusedBorrows++;
                    else { present(); gate.Return(); }     // (a broken gate: the use sees the torn entry)
                    tried.release();
                }
            }
        });
    }
    std::thread rebuilder([&]() {
        for (int f = 0; f < kFrames; f++) {
            frameStart.arrive_and_wait();
            held.acquire();
            if (!gate.TryBeginRebuild()) {
                refusedClaims++;
                if (gate.rebuilding.load()) traces++;
            } else {                                       // (a broken gate: rebuilt under the borrower)
                tear(); finish(); gate.EndRebuild();
            }
            probed.release();
            const int allPresents = (f + 1) * kBorrowers;
            for (int a = 0; a < kFreeClaims && presentsDone.load() < allPresents; a++) {
                if (gate.TryBeginRebuild()) { tear(); finish(); gate.EndRebuild(); rebuilds++; }
                else deferred++;                                         // borrowed: a later present
                for (int s = 0; s < kUse; s++) (void)entry.gen.load();   // spread the claims over the presents
            }
            for (int d; (d = presentsDone.load()) < allPresents;) presentsDone.wait(d);
            // Every present of this frame has returned its borrow (and nothing borrows until the next frame starts):
            // nothing can refuse this claim.
            const bool landed = gate.TryBeginRebuild();
            if (landed) { landedClaims++; tear(); }
            claimed.release();
            tried.acquire();
            if (gate.Borrowed()) traces++;
            if (landed) { finish(); gate.EndRebuild(); }
        }
    });
    for (auto& t : borrowers) t.join();
    rebuilder.join();

    CHECK(violations.load() == 0);
    CHECK(traces.load() == 0);
    CHECK(heldBorrows.load() == kFrames);
    CHECK(refusedClaims.load() == kFrames);
    CHECK(landedClaims.load() == kFrames);
    CHECK(refusedBorrows.load() == kFrames);
    CHECK(borrows.load() + backedOff.load() == kFrames * kBorrowers * kPresents);
    CHECK(entry.gen.load() == (uint32_t)(landedClaims.load() + rebuilds.load()));   // no claim landed elsewhere
    CHECK_FALSE(gate.Borrowed());
    CHECK_FALSE(gate.rebuilding.load());
    MESSAGE("free race: borrows " << borrows.load() << " (backed off " << backedOff.load() << "), rebuilds "
                                  << rebuilds.load() << " (deferred " << deferred.load() << ")");
}

TEST_CASE("FALD live: an acknowledgement word the host does not know counts as no answer (bounded, never forever)") {
    const unsigned ticks = 3;
    FaldPanelTrack t;
    t.Stage(L"A.bin");
    t.Sent(L"B.bin", 9);
    int asks = 0;
    for (int k = 0; k < 10; k++) {
        const FaldPanelStep step = FaldPanelTrackStep(t, 9, 0x77u, true, ticks);   // a future / garbage verdict word
        if (step == FaldPanelStep::None && FaldPanelTrackWantsRecompose(t, true, true, true)) asks++;
    }
    CHECK(asks == (int)ticks - 1);
    CHECK(t.verdict == FALD_PANEL_VERDICT_NO_ACK);
    CHECK(t.final);
    CHECK(t.heldPath == L"A.bin");
    CHECK(FaldPanelTrackPublishedGen(t) == 0u);
}

// ---------------------------------------------------------------------------------------------------------------------
// The live swap itself on WARP (dwm_hook/hook_fald.cpp SwapPanel, compiled into this exe with the test seams): a monitor's
// layer takes deliveries one after another (FaldTestDeliver = the delivery minus the named section), each swapped in at
// the next FaldAcquire. Against references from FRESH layers staged with each file (the synthetic panels of
// tests/test_fald_change.cpp): after every swap the output is the fresh layer's byte for byte (nothing of the previous
// file survives), a truncated delivery is refused and changes nothing, a file whose lattice does not fit the frame fails
// its build and the layer stays on the file it ran, and the process's private memory does not grow with the swaps.
// The core C and KC5. Always on.
// ---------------------------------------------------------------------------------------------------------------------
#define DLUT_HOOK_TESTING 1
#define FaldShadersReady HookFaldShadersReady   // the hook's name in the test exe (DesktopLUT.Tests.vcxproj)
#include <d3d11.h>
#include <psapi.h>
#include "../dwm_hook/hook_fald.h"
#include "../shared/fald_core_governor.h"       // g_faldCoreHoldOverride
#include "../shared/fald_core_mode.h"

std::vector<char> FaldSynthPanel(unsigned int cols, unsigned int rows, unsigned int cellW, unsigned int cellH, float curveExp,
                                 float kernelScale);   // tests/test_fald_change.cpp
std::vector<uint16_t> FaldSynthFrame(int W, int H);

namespace {
constexpr unsigned int kSwW = 640, kSwH = 270;

struct SwStage {
    std::string root;
    explicit SwStage(const std::vector<char>& panel) {
        char tmp[MAX_PATH] = {};
        GetTempPathA(MAX_PATH, tmp);
        root = std::string(tmp) + "dlut_fald_live_swap_" + std::to_string(GetCurrentProcessId());
        CreateDirectoryA(root.c_str(), nullptr);
        CreateDirectoryA((root + "\\fald").c_str(), nullptr);
        std::ofstream f(root + "\\fald\\0_0_hdr.bin", std::ios::binary);
        f.write(panel.data(), (std::streamsize)panel.size());
    }
    ~SwStage() {
        DeleteFileA((root + "\\fald\\0_0_hdr.bin").c_str());
        RemoveDirectoryA((root + "\\fald").c_str());
        RemoveDirectoryA(root.c_str());
    }
};

struct SwRig {
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ic = nullptr;
    ID3D11Texture2D* back = nullptr;
    ID3D11RenderTargetView* backRTV = nullptr;
    bool ok = false;
    SwRig() {
        D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
        if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, &fl, 1, D3D11_SDK_VERSION, &dev, nullptr, &ic))) return;
        D3D11_TEXTURE2D_DESC d = {};
        d.Width = kSwW; d.Height = kSwH; d.MipLevels = 1; d.ArraySize = 1; d.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        d.SampleDesc.Count = 1; d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        if (FAILED(dev->CreateTexture2D(&d, nullptr, &back)) || FAILED(dev->CreateRenderTargetView(back, nullptr, &backRTV))) return;
        ok = FaldInitShaders(dev, ic);
    }
    ~SwRig() {
        FaldReleaseAll();
        FaldReleaseShaders();
        if (backRTV) backRTV->Release();
        if (back) back->Release();
        if (ic) { ic->ClearState(); ic->Flush(); ic->Release(); }
        if (dev) dev->Release();
    }
    std::vector<uint8_t> ReadBack() {
        std::vector<uint8_t> out;
        D3D11_TEXTURE2D_DESC d; back->GetDesc(&d);
        d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ; d.MiscFlags = 0;
        ID3D11Texture2D* st = nullptr;
        if (FAILED(dev->CreateTexture2D(&d, nullptr, &st))) return out;
        ic->CopyResource(st, back);
        D3D11_MAPPED_SUBRESOURCE m;
        if (SUCCEEDED(ic->Map(st, 0, D3D11_MAP_READ, 0, &m))) {
            out.resize((size_t)kSwW * kSwH * 8);
            for (UINT y = 0; y < kSwH; y++)
                std::memcpy(out.data() + (size_t)y * kSwW * 8, (const uint8_t*)m.pData + (size_t)y * m.RowPitch, (size_t)kSwW * 8);
            ic->Unmap(st, 0);
        }
        st->Release();
        return out;
    }
    // One full present of the monitor at (0, 0) in HDR (a full-frame dirty rect); empty = the layer did not run.
    std::vector<uint8_t> Present(const std::vector<uint16_t>& frame, unsigned int coreMode) {
        DwmHookFaldTuning tuning = {};
        tuning.starEven = 0.8f; tuning.starTargetGain = 1.0f; tuning.starKeepNits = 100.0f; tuning.starStrength = 1.0f;
        tuning.starAreaLo = 40.0f; tuning.starAreaHi = 160.0f; tuning.starNbLo = 0.15f; tuning.starNbHi = 0.30f;
        tuning.starReach = 2u; tuning.starEvenReach = 8u;
        for (int attempt = 0; attempt < 8; attempt++) {
            ic->UpdateSubresource(back, 0, nullptr, frame.data(), kSwW * 8u, 0);
            FaldMonitor* m = FaldAcquire(0, 0, true, kSwW, kSwH, DXGI_FORMAT_R16G16B16A16_FLOAT);
            if (!m) return {};
            FaldSetLiveSettings(m, 0, 0, false, &tuning, 0, 0, false, coreMode);
            RECT full = { 0, 0, (LONG)kSwW, (LONG)kSwH };
            if (!FaldUpdateClean(m, back, &full, 1)) { FaldReturn(m); FaldMarkStale(0, 0); continue; }
            ic->CopyResource(FaldIntermediateTexture(m), FaldCleanTexture(m));
            const bool ran = FaldRun(m, backRTV, true);
            FaldReturn(m);
            ic->Flush();
            return ran ? ReadBack() : std::vector<uint8_t>();
        }
        return {};
    }
};
size_t SwPrivateBytes() {
    PROCESS_MEMORY_COUNTERS_EX pmc = {};
    pmc.cb = sizeof(pmc);
    if (!K32GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&pmc, sizeof(pmc))) return 0;
    return (size_t)pmc.PrivateUsage;
}
struct SwHoldGuard {
    int hold = g_faldCoreHoldOverride;
    ~SwHoldGuard() { g_faldCoreHoldOverride = hold; }
};
}  // namespace

TEST_CASE("FALD live: repeated live swaps on WARP - each output a fresh layer's, bad deliveries change nothing, memory flat") {
    const SwHoldGuard guard;
    g_faldCoreHoldOverride = 0;                  // a held run keeps the standing fields: not this case's subject
    const std::vector<char> panels[3] = {
        FaldSynthPanel(8, 6, 80, 45, 1.3f, 0.9f),    // A
        FaldSynthPanel(8, 6, 80, 45, 1.6f, 0.6f),    // B: another curve, other kernels
        FaldSynthPanel(16, 6, 40, 45, 1.3f, 0.9f),   // C: another zone lattice on the same frame
    };
    const char* names[3] = { "A", "B", "C" };
    const std::vector<char> wide = FaldSynthPanel(9, 6, 80, 45, 1.3f, 0.9f);   // 720 px of lattice on a 640-px frame
    const std::vector<uint16_t> frame = FaldSynthFrame((int)kSwW, (int)kSwH);
    for (unsigned int coreMode : { FALD_CORE_MODE_C, FALD_CORE_MODE_KC5 }) {
        const char* core = FaldCoreModeName(coreMode);
        std::vector<uint8_t> ref[3];
        for (int p = 0; p < 3; p++) {
            const SwStage stage(panels[p]);
            SwRig rig;
            REQUIRE(rig.ok);
            REQUIRE(FaldLoadPanelFiles(stage.root.c_str()) == 1);
            ref[p] = rig.Present(frame, coreMode);
            REQUIRE_MESSAGE(ref[p].size() == (size_t)kSwW * kSwH * 8, core << ": the fresh layer on " << names[p] << " did not run");
        }
        CHECK_MESSAGE(ref[0] != ref[1], core << ": panels A and B give the same output (the case cannot see a swap)");
        CHECK_MESSAGE(ref[0] != ref[2], core << ": panels A and C give the same output (the case cannot see a swap)");

        const SwStage stage(panels[0]);
        SwRig rig;
        REQUIRE(rig.ok);
        REQUIRE(FaldLoadPanelFiles(stage.root.c_str()) == 1);
        REQUIRE(rig.Present(frame, coreMode) == ref[0]);
        unsigned int gen = 1;
        int current = 0;
        auto swapTo = [&](int p, const char* why) {
            CHECK_MESSAGE(FaldTestDeliver(0, 0, true, gen++, panels[p].data(), panels[p].size()), core << " " << why << ": delivery of " << names[p] << " refused");
            const std::vector<uint8_t> out = rig.Present(frame, coreMode);
            CHECK_MESSAGE(out == ref[p], core << " " << why << ": after the swap to " << names[p] << " the output is not a fresh layer's");
            current = p;
        };
        for (int i = 0; i < 6; i++) swapTo((current + 1) % 3, "warm-up");
        const size_t before = SwPrivateBytes();
        for (int i = 0; i < 30; i++) {
            swapTo((current + 1 + (i % 2)) % 3, "swap");
            if (i == 10) {
                // a truncated file: refused at the delivery, the layer keeps what it ran
                std::vector<char> cut(panels[1].begin(), panels[1].begin() + (std::ptrdiff_t)(panels[1].size() / 2));
                CHECK_MESSAGE(!FaldTestDeliver(0, 0, true, gen++, cut.data(), cut.size()), core << ": a truncated delivery was ingested");
                CHECK_MESSAGE(rig.Present(frame, coreMode) == ref[current], core << ": a refused delivery changed the output");
            }
            if (i == 20) {
                // a lattice wider than the frame: parsed, ingested, its build fails at the swap, the layer stays on its file
                CHECK_MESSAGE(FaldTestDeliver(0, 0, true, gen++, wide.data(), wide.size()), core << ": the wide-lattice file was refused at the delivery (it parses)");
                CHECK_MESSAGE(rig.Present(frame, coreMode) == ref[current], core << ": a file that could not be built changed the output");
                CHECK_MESSAGE(rig.Present(frame, coreMode) == ref[current], core << ": the failed swap was retried or left the layer changed");
            }
        }
        const size_t after = SwPrivateBytes();
        const double growthMb = after > before ? (double)(after - before) / (1024.0 * 1024.0) : 0.0;
        MESSAGE(core << ": private bytes over 30 live swaps " << before << " -> " << after << " (+" << growthMb << " MB)");
        CHECK_MESSAGE((before == 0 || growthMb < 32.0), core << ": private memory grew " << growthMb << " MB over 30 swaps (a swap leaks)");
    }
}

// ---------------------------------------------------------------------------------------------
// shared/fald_d3d.h: the one CB packer, CB upload, settings key and resource factories both hosts run
// ---------------------------------------------------------------------------------------------
#include "../shared/fald_d3d.h"
#include "../shared/fald_conv_tune.h"        // FaldConvTuneDeviceKey (the adapter key's reference)

namespace {

// A panel whose every CB-carried field has its own value (an FLD5 ctxpow file with a boost and a pedestal colour).
FaldPanelParams CbPanel() {
    FaldPanelParams p;
    p.cols = 48; p.rows = 24; p.sub = 2; p.cellW = 54; p.cellH = 45; p.originX = 3; p.originY = 5;
    p.latW = 2592; p.latH = 1080;
    p.reachTrueC = 7; p.reachTrueR = 6; p.reachEstC = 5; p.reachEstR = 4; p.curveN = 256;
    p.white = 600.5f; p.tmin = 0.0021f; p.area0 = 0.37f; p.gainMin = 0.25f; p.gainMax = 4.5f; p.driveFloor = 0.0007f;
    p.w[0] = 0.21f; p.w[1] = 0.71f; p.w[2] = 0.08f; p.curveLogMin = -9.5f; p.curveLogMax = 0.25f;
    p.fadeLo = 0.005f; p.fadeHi = 0.04f; p.gainSmoothCells = 0.4f; p.lumFadeLo = 0.6f; p.lumFadeHi = 6.0f;
    p.pedRGB[0] = 1.1f; p.pedRGB[1] = 0.95f; p.pedRGB[2] = 1.2f; p.hasPedColour = true;
    p.chromaGain = 0.8f; p.chromaLo = 0.7f; p.chromaHi = 7.0f;
    p.transfer = FALD_TRANSFER_GAMMA; p.sdrGamma = 2.31f;
    p.boostN = 3; p.hasBoost = true;
    p.boostLitNits = 0.36f; p.boostLitFrac = 0.01f; p.boostDimNits = 0.012f; p.boostDimFrac = 0.2f;
    p.boostRule = FALD_BOOST_RULE_MEAN; p.boostMeanGamma = 0.63f; p.boostMeanThresh = 0.07f;
    p.statKind = FALD_STAT_CTXPOW; p.ctxM0 = 0.11f; p.ctxGLit = 0.22f; p.ctxFloor = 0.033f; p.ctxEps = 0.044f;
    return p;
}
FaldCBParams CbInputs(const FaldPanelParams& p) {
    FaldCBParams in;
    in.params = &p;
    in.width = 2600; in.height = 1090; in.roundIdx = 1; in.blurDir = 1; in.boostOn = true; in.view = -1;
    in.debugMode = 7; in.pedMode = 1; in.starOn = true;
    in.star.even = 0.81f; in.star.targetGain = 1.02f; in.star.capNits = 3.0f; in.star.strength = 0.9f;
    in.star.areaLo = 41.0f; in.star.areaHi = 161.0f; in.star.peakHi = 2.0f; in.star.nbLo = 0.16f; in.star.nbHi = 0.31f;
    in.star.reach = 3; in.star.evenReach = 9; in.star.targetSigma = 0.5f; in.star.keepNits = 101.0f;
    in.clkRunSeq = 17; in.clkRestFlags = 0x5u;
    in.clkW[0] = 0.3f; in.clkW[1] = 0.7f;
    in.clkFactor[0] = 0.11f; in.clkFactor[1] = 0.22f; in.clkFactor[2] = 0.33f; in.clkFactor[3] = 0.44f;
    in.runMode = 0x00020101u;
    return in;
}
uint32_t FBits(float f) { uint32_t u; std::memcpy(&u, &f, 4); return u; }

// The settings keys exactly as the two hosts computed them before the extraction (src/fald.cpp / dwm_hook/hook_fald.cpp
// SettingsKey, 2026-12-15): the shared function must give these same 64 bits.
unsigned long long OldOverlayKey(const uint32_t w6[6], const FaldCBStar& star, const FaldTemporalSettings& ts) {
    unsigned long long h = 1469598103934665603ull;
    auto mix = [&h](const void* p, size_t n) { const unsigned char* b = (const unsigned char*)p; for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 1099511628211ull; } };
    mix(w6, 6 * sizeof(uint32_t));
    mix(&star, sizeof(star));
    mix(&ts, sizeof(ts));
    return h;
}
unsigned long long OldHookKey(const uint32_t w7[7], bool starOn, const float sf[11], const uint32_t su[2], const FaldTemporalSettings& ts) {
    unsigned long long h = 1469598103934665603ull;
    auto mix = [&h](const void* p, size_t n) { const unsigned char* b = (const unsigned char*)p; for (size_t i = 0; i < n; i++) { h ^= b[i]; h *= 1099511628211ull; } };
    mix(w7, 7 * sizeof(uint32_t));
    if (starOn) { mix(sf, 11 * sizeof(float)); mix(su, 2 * sizeof(uint32_t)); }
    mix(&ts, sizeof(ts));
    return h;
}

struct WarpDevice {
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ic = nullptr;
    WarpDevice() { D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ic); }
    ~WarpDevice() { if (ic) { ic->ClearState(); ic->Flush(); ic->Release(); } if (dev) dev->Release(); }
};
}  // namespace

TEST_CASE("FALD CB words: FaldFillCBWords puts every input in its word (FLD1..FLD5 words, starfield, clock, pads zero)") {
    static_assert(FALD_CB_BYTES == 352, "the CB is 88 words");
    const FaldPanelParams p = CbPanel();
    const FaldCBParams in = CbInputs(p);
    uint32_t w[FALD_CB_BYTES / 4u];
    std::memset(w, 0xAB, sizeof(w));   // the packer must clear what it does not write
    FaldFillCBWords(in, w);
    const float* f = (const float*)w;
    CHECK(w[0] == 2600u); CHECK(w[1] == 1090u); CHECK(w[2] == 48u); CHECK(w[3] == 24u);
    CHECK(w[4] == 2u); CHECK(w[5] == 54u); CHECK(w[6] == 45u); CHECK(w[7] == 1u);
    CHECK(w[8] == 7u); CHECK(w[9] == 6u); CHECK(w[10] == 5u); CHECK(w[11] == 4u); CHECK(w[12] == 256u);
    CHECK(FBits(f[13]) == FBits(p.white)); CHECK(FBits(f[14]) == FBits(p.tmin)); CHECK(FBits(f[15]) == FBits(p.area0));
    CHECK(FBits(f[16]) == FBits(p.w[0])); CHECK(FBits(f[18]) == FBits(p.w[2])); CHECK(FBits(f[19]) == FBits(p.gainMin));
    CHECK(FBits(f[20]) == FBits(p.gainMax)); CHECK(FBits(f[21]) == FBits(p.driveFloor));
    CHECK(FBits(f[22]) == FBits(p.curveLogMin)); CHECK(FBits(f[23]) == FBits(p.curveLogMax));
    CHECK(w[24] == 7u); CHECK(w[25] == 3u); CHECK(w[26] == 5u); CHECK(w[27] == 1u);
    CHECK(FBits(f[28]) == FBits(p.fadeLo)); CHECK(FBits(f[29]) == FBits(p.fadeHi));
    CHECK(FBits(f[30]) == FBits(p.gainSmoothCells * (float)p.sub));
    CHECK(w[31] == FALD_TRANSFER_GAMMA);
    CHECK(FBits(f[32]) == FBits(p.lumFadeLo)); CHECK(FBits(f[33]) == FBits(p.lumFadeHi));
    CHECK(w[34] == 3u);                                           // boost on, the file has one: its steps
    CHECK(w[35] == 1u);                                           // the starfield runs
    CHECK(FBits(f[36]) == FBits(p.tmin * p.pedRGB[0])); CHECK(FBits(f[38]) == FBits(p.tmin * p.pedRGB[2]));
    CHECK(w[39] == 1u);                                           // pedMode 1 and the file has a colour
    CHECK(FBits(f[40]) == FBits(p.chromaGain)); CHECK(FBits(f[41]) == FBits(p.chromaLo)); CHECK(FBits(f[42]) == FBits(p.chromaHi));
    CHECK(FBits(f[43]) == FBits(p.sdrGamma));
    CHECK(w[44] == 17u); CHECK(w[45] == 0x5u);
    CHECK(FBits(f[48]) == FBits(p.boostLitNits)); CHECK(FBits(f[51]) == FBits(p.boostDimFrac));
    CHECK(FBits(f[52]) == FBits(in.star.even)); CHECK(FBits(f[54]) == FBits(in.star.targetGain));
    CHECK(FBits(f[55]) == FBits(in.star.capNits)); CHECK(FBits(f[56]) == FBits(in.star.strength));
    CHECK(FBits(f[57]) == FBits(in.star.areaLo)); CHECK(FBits(f[58]) == FBits(in.star.areaHi));
    CHECK(FBits(f[59]) == FBits(in.star.peakHi)); CHECK(FBits(f[60]) == FBits(in.star.nbLo)); CHECK(FBits(f[61]) == FBits(in.star.nbHi));
    CHECK(w[62] == 3u); CHECK(w[63] == 9u);
    CHECK(FBits(f[64]) == FBits(in.star.targetSigma)); CHECK(FBits(f[65]) == FBits(in.star.keepNits));
    CHECK(FBits(f[66]) == FBits(0.3f)); CHECK(FBits(f[67]) == FBits(0.7f));
    CHECK(FBits(f[68]) == FBits(0.11f)); CHECK(FBits(f[71]) == FBits(0.44f));
    CHECK(w[72] == FALD_BOOST_RULE_MEAN); CHECK(FBits(f[73]) == FBits(p.boostMeanGamma)); CHECK(FBits(f[74]) == FBits(p.boostMeanThresh));
    CHECK(w[76] == 2592u); CHECK(w[77] == 1080u); CHECK(w[79] == 0x00020101u);
    CHECK(w[80] == FALD_STAT_CTXPOW); CHECK(FBits(f[81]) == FBits(p.ctxM0)); CHECK(FBits(f[82]) == FBits(p.ctxGLit));
    CHECK(FBits(f[83]) == FBits(p.ctxFloor)); CHECK(FBits(f[84]) == FBits(p.ctxEps));
    for (unsigned int k : { 46u, 47u, 53u, 75u, 78u, 85u, 86u }) CHECK_MESSAGE(w[k] == 0u, "pad / retired word " << k);
    CHECK(w[87] == FaldStarSpan(in.star.areaHi)); CHECK(w[87] == 12u);   // the starfield's span: always from the areaHi in effect
    for (unsigned int k = 88; k < FALD_CB_BYTES / 4u; k++) CHECK_MESSAGE(w[k] == 0u, "word past the layout " << k);

    SUBCASE("the switches: boost off or no boost in the file, pedestal without a colour, a view, chroma following lumFade") {
        FaldPanelParams q = CbPanel();
        FaldCBParams a = CbInputs(q);
        a.boostOn = false;
        FaldFillCBWords(a, w); CHECK(w[34] == 0u);
        a.boostOn = true; q.hasBoost = false;
        FaldFillCBWords(a, w); CHECK(w[34] == 0u);
        q.hasPedColour = false;
        FaldFillCBWords(a, w); CHECK(w[39] == 0u);
        q.hasPedColour = true; a.pedMode = 0;
        FaldFillCBWords(a, w); CHECK(w[39] == 0u);
        a.view = 0;
        FaldFillCBWords(a, w); CHECK(w[24] == 0u);   // the exempt draws: the view off whatever debugMode says
        a.starOn = false;
        FaldFillCBWords(a, w); CHECK(w[35] == 0u);
        CHECK(w[87] == 0u);                                          // no star pass reads the span
        CHECK(FBits(((const float*)w)[52]) == FBits(a.star.even));   // the star words are written with the feature off too
        q.chromaLo = -1.0f; q.chromaHi = -1.0f;
        FaldFillCBWords(a, w);
        CHECK(FBits(((const float*)w)[41]) == FBits(q.lumFadeLo)); CHECK(FBits(((const float*)w)[42]) == FBits(q.lumFadeHi));
    }
    SUBCASE("an FLD1-style file (area law, PQ, no boost / colour): the FLD5 words carry the area law, the rest unchanged") {
        FaldPanelParams q;   // the loader's defaults for everything a FLD1 file does not carry
        q.cols = 8; q.rows = 6; q.sub = 1; q.cellW = 80; q.cellH = 45; q.latW = 640; q.latH = 270; q.curveN = 64;
        FaldCBParams a;
        a.params = &q; a.width = 640; a.height = 360;
        FaldFillCBWords(a, w);
        CHECK(w[31] == FALD_TRANSFER_PQ); CHECK(w[34] == 0u); CHECK(w[35] == 0u); CHECK(w[39] == 0u);
        CHECK(w[80] == FALD_STAT_AREA); CHECK(FBits(((const float*)w)[84]) == FBits(0.05f));
        CHECK(w[24] == 0u); CHECK(w[79] == 0u);
    }
}

TEST_CASE("FALD CB words: word 87 is the starfield's span, from the areaHi in effect") {
    const FaldPanelParams p = CbPanel();
    uint32_t ref[FALD_CB_BYTES / 4u], w[FALD_CB_BYTES / 4u];
    FaldFillCBWords(CbInputs(p), ref);
    struct Span { float areaHi; uint32_t px; };
    for (const Span& s : { Span{ 160.0f, 12u }, Span{ 640.0f, 25u }, Span{ 107.0f, 10u }, Span{ 1024.0f, 31u }, Span{ 12.0f, 4u } }) {
        CAPTURE(s.areaHi);
        FaldCBParams in = CbInputs(p);
        in.star.areaHi = s.areaHi;
        std::memset(w, 0xAB, sizeof(w));
        FaldFillCBWords(in, w);
        CHECK(w[87] == s.px); CHECK(w[87] == FaldStarSpan(s.areaHi));
        for (unsigned int k = 0; k < FALD_CB_BYTES / 4u; k++)
            if (k != 58u && k != 87u) CHECK_MESSAGE(w[k] == ref[k], "word " << k << " depends on areaHi");
    }
}

TEST_CASE("FALD CB words: the fused star graph's two words (85 starFuse, 86 starRunSeq) exist only while the starfield runs") {
    const FaldPanelParams p = CbPanel();
    const FaldCBParams plain = CbInputs(p);                        // the starfield on, the graph unfused (both words 0)
    uint32_t ref[FALD_CB_BYTES / 4u], w[FALD_CB_BYTES / 4u];
    FaldFillCBWords(plain, ref);
    const uint32_t span = FaldStarSpan(plain.star.areaHi);
    CHECK(ref[35] == 1u); CHECK(ref[85] == 0u); CHECK(ref[86] == 0u); CHECK(ref[87] == span);
    struct Pair { uint32_t fuse, seq; };
    for (const Pair& v : { Pair{ 1u, 1u }, Pair{ 2u, 0x1FFFFFFFu }, Pair{ 1u, 0xFFFFFFFFu }, Pair{ 0u, 7u } }) {
        CAPTURE(v.fuse); CAPTURE(v.seq);
        FaldCBParams in = plain;
        in.starFuse = v.fuse; in.starRunSeq = v.seq;
        std::memset(w, 0xAB, sizeof(w));
        FaldFillCBWords(in, w);
        CHECK(w[85] == v.fuse); CHECK(w[86] == v.seq); CHECK(w[87] == span);
        for (unsigned int k = 0; k < FALD_CB_BYTES / 4u; k++)      // and nothing else moves
            if (k != 85u && k != 86u) CHECK_MESSAGE(w[k] == ref[k], "word " << k << " depends on the star graph");
        // the starfield off: whatever the host left in the two inputs, the CB is the one without the graph
        in.starOn = false;
        FaldCBParams off = plain;
        off.starOn = false;
        uint32_t refOff[FALD_CB_BYTES / 4u];
        FaldFillCBWords(off, refOff);
        std::memset(w, 0xAB, sizeof(w));
        FaldFillCBWords(in, w);
        CHECK(w[35] == 0u); CHECK(w[85] == 0u); CHECK(w[86] == 0u); CHECK(w[87] == 0u);
        CHECK(std::memcmp(w, refOff, FALD_CB_BYTES) == 0);
    }
}

TEST_CASE("FALD CB words: FaldUploadCBIfChanged writes the buffer once per change and keeps the shadow") {
    uint32_t words[FALD_CB_BYTES / 4u] = {};
    uint32_t shadow[FALD_CB_BYTES / 4u] = {};
    bool valid = false;
    FaldUploadCBIfChanged(nullptr, nullptr, words, shadow, valid);   // no buffer (a failed build): nothing
    CHECK(!valid);
    WarpDevice d;
    if (!d.dev) { MESSAGE("WARP unavailable: upload half skipped"); return; }
    D3D11_BUFFER_DESC cbd = {};
    cbd.ByteWidth = FALD_CB_BYTES;
    cbd.Usage = D3D11_USAGE_DYNAMIC; cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER; cbd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    ID3D11Buffer* cb = nullptr;
    REQUIRE(SUCCEEDED(d.dev->CreateBuffer(&cbd, nullptr, &cb)));
    D3D11_BUFFER_DESC sd = {};
    sd.ByteWidth = FALD_CB_BYTES; sd.Usage = D3D11_USAGE_STAGING; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Buffer* st = nullptr;
    REQUIRE(SUCCEEDED(d.dev->CreateBuffer(&sd, nullptr, &st)));
    auto readBack = [&](uint32_t out[FALD_CB_BYTES / 4u]) {
        d.ic->CopyResource(st, cb);
        D3D11_MAPPED_SUBRESOURCE m;
        REQUIRE(SUCCEEDED(d.ic->Map(st, 0, D3D11_MAP_READ, 0, &m)));
        std::memcpy(out, m.pData, FALD_CB_BYTES);
        d.ic->Unmap(st, 0);
    };
    const FaldPanelParams p = CbPanel();
    FaldFillCBWords(CbInputs(p), words);
    FaldUploadCBIfChanged(d.ic, cb, words, shadow, valid);
    CHECK(valid);
    CHECK(std::memcmp(shadow, words, FALD_CB_BYTES) == 0);
    uint32_t got[FALD_CB_BYTES / 4u];
    readBack(got);
    CHECK(std::memcmp(got, words, FALD_CB_BYTES) == 0);
    // a change is written; the shadow follows it
    FaldCBParams in2 = CbInputs(p);
    in2.roundIdx = 0;
    FaldFillCBWords(in2, words);
    FaldUploadCBIfChanged(d.ic, cb, words, shadow, valid);
    readBack(got);
    CHECK(got[7] == 0u);
    CHECK(std::memcmp(got, words, FALD_CB_BYTES) == 0);
    // an invalid shadow forces the write even when it matches
    valid = false;
    FaldUploadCBIfChanged(d.ic, cb, words, shadow, valid);
    CHECK(valid);
    st->Release(); cb->Release();
}

TEST_CASE("FALD settings key: each host's key is the one it hashed before the extraction, and every input moves it") {
    FaldTemporalSettings ts;
    ts.mode = FALD_TEMPORAL_PANEL; ts.clockClosure = 0.42f; ts.clockParity = 1;
    FaldCBStar star;
    star.even = 0.8f; star.targetGain = 1.0f; star.capNits = 0.0f; star.strength = 1.0f; star.areaLo = 40.0f; star.areaHi = 160.0f;
    star.peakHi = 0.0f; star.nbLo = 0.15f; star.nbHi = 0.30f; star.reach = 2; star.evenReach = 8; star.targetSigma = 0.0f; star.keepNits = 100.0f;
    static_assert(sizeof(FaldCBStar) == 52, "the star words 52-65 as 13 four-byte fields");

    // the overlay: six words, the star block always
    FaldSettingsKeyIn o;
    o.debugMode = 3; o.pedMode = 1; o.starOn = 1; o.gainFused = 1; o.convVariant = 2; o.core2Mode = 0x5u;
    o.star = &star; o.starBytes = sizeof(star); o.temporal = &ts;
    const uint32_t w6[6] = { 3, 1, 1, 1, 2, 0x5u };
    CHECK(FaldComputeSettingsKey(o) == OldOverlayKey(w6, star, ts));

    // the hook: seven words (+ the panel generation), the star block only while the starfield runs
    const float sf[11] = { star.even, star.targetGain, star.targetSigma, star.keepNits, star.capNits, star.strength,
                           star.areaLo, star.areaHi, star.peakHi, star.nbLo, star.nbHi };
    const uint32_t su[2] = { star.reach, star.evenReach };
    FaldSettingsKeyStarHook hs;
    std::memcpy(hs.f, sf, sizeof(sf)); hs.u[0] = su[0]; hs.u[1] = su[1];
    FaldSettingsKeyIn k = o;
    k.hasPanelGen = true; k.panelGen = 9; k.star = &hs; k.starBytes = sizeof(hs);
    const uint32_t w7[7] = { 3, 1, 1, 1, 2, 0x5u, 9 };
    CHECK(FaldComputeSettingsKey(k) == OldHookKey(w7, true, sf, su, ts));
    FaldSettingsKeyIn kOff = k;
    kOff.starOn = 0; kOff.star = nullptr; kOff.starBytes = 0;
    const uint32_t w7off[7] = { 3, 1, 0, 1, 2, 0x5u, 9 };
    CHECK(FaldComputeSettingsKey(kOff) == OldHookKey(w7off, false, sf, su, ts));

    // every input moves the key
    const unsigned long long base = FaldComputeSettingsKey(k);
    auto moved = [&](void (*edit)(FaldSettingsKeyIn&, FaldSettingsKeyStarHook&, FaldTemporalSettings&), const char* what) {
        FaldSettingsKeyIn a = k;
        FaldSettingsKeyStarHook s2 = hs;
        FaldTemporalSettings t2 = ts;
        a.star = &s2; a.temporal = &t2;
        edit(a, s2, t2);
        CHECK_MESSAGE(FaldComputeSettingsKey(a) != base, what << " does not move the key");
    };
    moved([](FaldSettingsKeyIn& a, FaldSettingsKeyStarHook&, FaldTemporalSettings&) { a.debugMode = 4; }, "debugMode");
    moved([](FaldSettingsKeyIn& a, FaldSettingsKeyStarHook&, FaldTemporalSettings&) { a.pedMode = 0; }, "pedMode");
    moved([](FaldSettingsKeyIn& a, FaldSettingsKeyStarHook&, FaldTemporalSettings&) { a.starOn = 0; }, "starOn");
    moved([](FaldSettingsKeyIn& a, FaldSettingsKeyStarHook&, FaldTemporalSettings&) { a.gainFused = 0; }, "gainFused");
    moved([](FaldSettingsKeyIn& a, FaldSettingsKeyStarHook&, FaldTemporalSettings&) { a.convVariant = 3; }, "convVariant");
    moved([](FaldSettingsKeyIn& a, FaldSettingsKeyStarHook&, FaldTemporalSettings&) { a.core2Mode = 0; }, "core2Mode");
    moved([](FaldSettingsKeyIn& a, FaldSettingsKeyStarHook&, FaldTemporalSettings&) { a.panelGen = 10; }, "panelGen");
    moved([](FaldSettingsKeyIn& a, FaldSettingsKeyStarHook&, FaldTemporalSettings&) { a.hasPanelGen = false; }, "hasPanelGen");
    moved([](FaldSettingsKeyIn& a, FaldSettingsKeyStarHook&, FaldTemporalSettings&) { a.star = nullptr; a.starBytes = 0; }, "the star block");
    for (int i = 0; i < 11; i++) {
        FaldSettingsKeyIn a = k;
        FaldSettingsKeyStarHook s2 = hs;
        s2.f[i] += 0.125f;
        a.star = &s2;
        CHECK_MESSAGE(FaldComputeSettingsKey(a) != base, "star float " << i << " does not move the key");
    }
    for (int i = 0; i < 2; i++) {
        FaldSettingsKeyIn a = k;
        FaldSettingsKeyStarHook s2 = hs;
        s2.u[i] += 1u;
        a.star = &s2;
        CHECK_MESSAGE(FaldComputeSettingsKey(a) != base, "star uint " << i << " does not move the key");
    }
    moved([](FaldSettingsKeyIn&, FaldSettingsKeyStarHook&, FaldTemporalSettings& t) { t.mode = FALD_TEMPORAL_OFF; }, "temporal mode");
    moved([](FaldSettingsKeyIn&, FaldSettingsKeyStarHook&, FaldTemporalSettings& t) { t.clockClosure = 0.5f; }, "clock closure");
    moved([](FaldSettingsKeyIn&, FaldSettingsKeyStarHook&, FaldTemporalSettings& t) { t.clockParity = 0; }, "clock parity");
    // the same inputs, the same key
    FaldSettingsKeyIn same = k;
    FaldSettingsKeyStarHook hs2 = hs;
    FaldTemporalSettings ts2 = ts;
    same.star = &hs2; same.temporal = &ts2;
    CHECK(FaldComputeSettingsKey(same) == base);
}

// The fused star graph's bit in the key (shared/fald_d3d.h FaldSettingsKeyIn::starFuse): without it the key is the one both
// hosts always hashed — held here to the numbers themselves, computed OUTSIDE this code base (FNV-1a over the documented
// byte layout), so neither the function nor its "old" twins above can move together unnoticed. With it the key differs:
// switching graphs forces a full run, which is what makes the zone gate and the standing textures belong to one graph.
TEST_CASE("FALD settings key: frozen without the fused star graph, another key with it (overlay and hook)") {
    FaldTemporalSettings ts;
    ts.mode = FALD_TEMPORAL_PANEL; ts.clockClosure = 0.42f; ts.clockParity = 1;
    FaldCBStar star;
    star.even = 0.8f; star.targetGain = 1.0f; star.capNits = 0.0f; star.strength = 1.0f; star.areaLo = 40.0f; star.areaHi = 160.0f;
    star.peakHi = 0.0f; star.nbLo = 0.15f; star.nbHi = 0.30f; star.reach = 2; star.evenReach = 8; star.targetSigma = 0.0f; star.keepNits = 100.0f;
    FaldSettingsKeyStarHook hs = { { star.even, star.targetGain, star.targetSigma, star.keepNits, star.capNits, star.strength,
                                     star.areaLo, star.areaHi, star.peakHi, star.nbLo, star.nbHi }, { star.reach, star.evenReach } };
    FaldSettingsKeyIn overlay;
    overlay.debugMode = 3; overlay.pedMode = 1; overlay.starOn = 1; overlay.gainFused = 1; overlay.convVariant = 2; overlay.core2Mode = 0x5u;
    overlay.star = &star; overlay.starBytes = sizeof(star); overlay.temporal = &ts;
    FaldSettingsKeyIn hook = overlay;
    hook.hasPanelGen = true; hook.panelGen = 9; hook.star = &hs; hook.starBytes = sizeof(hs);
    FaldSettingsKeyIn hookOff = hook;
    hookOff.starOn = 0; hookOff.star = nullptr; hookOff.starBytes = 0;

    CHECK(!overlay.starFuse);                                      // the default = the key without the graph
    struct Row { const char* host; FaldSettingsKeyIn in; unsigned long long unfused, fused; };
    const Row rows[] = {
        { "overlay", overlay, 0x72B26C42E1B8D761ull, 0x61F6B551D0C272CAull },
        { "hook", hook, 0xC333E7D237240318ull, 0xDE77780F186851F7ull },
        { "hook, starfield off", hookOff, 0xC7787D4505EED99Eull, 0xC3732DEFFE87324Dull },
    };
    for (const Row& r : rows) {
        CAPTURE(r.host);
        FaldSettingsKeyIn in = r.in;
        in.starFuse = false;
        const unsigned long long unfused = FaldComputeSettingsKey(in);
        CHECK(unfused == r.unfused);
        in.starFuse = true;
        const unsigned long long fused = FaldComputeSettingsKey(in);
        CHECK(fused != unfused);
        CHECK(fused == r.fused);
        in.starFuse = false;                                       // and back: the same key again, no state anywhere
        CHECK(FaldComputeSettingsKey(in) == r.unfused);
    }
}

TEST_CASE("FALD d3d factories: the descs both hosts create, on WARP; the adapter key is the conv tune's") {
    WarpDevice d;
    if (!d.dev) { MESSAGE("WARP unavailable: skipped"); return; }
    CHECK(FaldAdapterKeyFromDevice(d.dev) == FaldConvTuneDeviceKey(d.dev));
    CHECK(FaldAdapterKeyFromDevice(nullptr) == FaldConvTuneDeviceKey(nullptr));
    CHECK(!FaldMakeRWTexture(nullptr, 4, 4, nullptr, nullptr, nullptr));   // no device: false, nothing touched

    ID3D11Texture2D* tex = nullptr; ID3D11UnorderedAccessView* uav = nullptr; ID3D11ShaderResourceView* srv = nullptr;
    REQUIRE(FaldMakeRWTexture(d.dev, 48, 24, &tex, &uav, &srv, DXGI_FORMAT_R32G32_FLOAT));
    D3D11_TEXTURE2D_DESC td; tex->GetDesc(&td);
    CHECK(td.Width == 48u); CHECK(td.Height == 24u); CHECK(td.Format == DXGI_FORMAT_R32G32_FLOAT);
    CHECK(td.Usage == D3D11_USAGE_DEFAULT); CHECK(td.BindFlags == (UINT)(D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS));
    FaldSafeRelease(srv); FaldSafeRelease(uav); FaldSafeRelease(tex);
    CHECK(tex == nullptr);

    ID3D11Buffer* buf = nullptr;
    REQUIRE(FaldMakeZonePartBuffer(d.dev, 10, &buf, &uav));
    D3D11_BUFFER_DESC bd; buf->GetDesc(&bd);
    CHECK(bd.ByteWidth == 320u); CHECK(bd.StructureByteStride == 32u); CHECK(bd.BindFlags == (UINT)D3D11_BIND_UNORDERED_ACCESS);
    CHECK(bd.MiscFlags == (UINT)D3D11_RESOURCE_MISC_BUFFER_STRUCTURED);
    FaldSafeRelease(uav); FaldSafeRelease(buf);

    const float data[8] = { 1, 2, 3, 4, 5, 6, 7, 8 };
    REQUIRE(FaldMakeFloatBuffer(d.dev, data, 8, &buf, &srv));
    buf->GetDesc(&bd);
    CHECK(bd.ByteWidth == 32u); CHECK(bd.Usage == D3D11_USAGE_IMMUTABLE); CHECK(bd.BindFlags == (UINT)D3D11_BIND_SHADER_RESOURCE);
    ID3D11ShaderResourceView* srv4 = nullptr;
    REQUIRE(FaldMakeFloat4View(d.dev, buf, 8, &srv4));
    D3D11_SHADER_RESOURCE_VIEW_DESC vd; srv4->GetDesc(&vd);
    CHECK(vd.Format == DXGI_FORMAT_R32G32B32A32_FLOAT); CHECK(vd.Buffer.NumElements == 2u);
    FaldSafeRelease(srv4); FaldSafeRelease(srv); FaldSafeRelease(buf);

    for (UINT count : { 2u, (UINT)FALD_CHANGE_FLAGS, 100u }) {   // 100: past the stack zeros
        REQUIRE(FaldMakeCounterBuffer(d.dev, count, &buf, &uav));
        buf->GetDesc(&bd);
        CHECK(bd.ByteWidth == count * 4u); CHECK(bd.StructureByteStride == 4u);
        FaldSafeRelease(uav); FaldSafeRelease(buf);
    }
    REQUIRE(FaldMakeZoneList(d.dev, 1152, &buf, &srv));
    buf->GetDesc(&bd);
    CHECK(bd.ByteWidth == 1152u * 4u); CHECK(bd.Usage == D3D11_USAGE_DYNAMIC); CHECK(bd.CPUAccessFlags == (UINT)D3D11_CPU_ACCESS_WRITE);
    FaldSafeRelease(srv); FaldSafeRelease(buf);
    REQUIRE(FaldMakeArgsBuffer(d.dev, &buf, &uav));
    buf->GetDesc(&bd);
    CHECK(bd.ByteWidth == FALD_ARGS_BYTES);
    CHECK(bd.MiscFlags == (UINT)(D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS | D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS));
    FaldSafeRelease(uav); FaldSafeRelease(buf);

    const float curve[16] = {};
    REQUIRE(FaldMakeCurveTexture(d.dev, curve, 16, &tex, &srv));
    tex->GetDesc(&td);
    CHECK(td.Width == 16u); CHECK(td.Height == 1u); CHECK(td.Format == DXGI_FORMAT_R32_FLOAT); CHECK(td.Usage == D3D11_USAGE_IMMUTABLE);
    FaldSafeRelease(srv); FaldSafeRelease(tex);
}

// The fused star graph's buffers (shared/fald_d3d.h): starGate / starList (FaldMakeTypedUintBuffer) and starPart
// (FaldMakeZonePartBufferSRV), sized by shared/fald_shader.h. The gate and the list must be zero at creation: S3 reads the
// previous run's act flags from the gate on its very first run.
TEST_CASE("FALD d3d factories: the fused star graph's typed uint buffer and the readable slice partials, on WARP") {
    CHECK(FaldStarGateWords(1u) == 3u); CHECK(FaldStarGateWords(2304u) == 4609u);      // threshold, act per zone + the word
    CHECK(FaldStarPartRecords(24u, 2u) == 96u); CHECK(FaldStarPartRecords(48u, 1u) == 96u);   // two records per slice
    static_assert(FALD_ARGS_BYTES == 416u, "the star list's two slots and S3's end the arguments buffer");
    CHECK(FaldArgsLate(FALD_ARGS_STAT0_STAR)); CHECK(FaldArgsLate(FALD_ARGS_STAT0_STAR_COMBINE));   // S3 counts these up ...
    CHECK(!FaldArgsLate(FALD_ARGS_STAR_S3));                                                        // ... and is itself dispatched from the first

    ID3D11Buffer* buf = nullptr; ID3D11UnorderedAccessView* uav = nullptr; ID3D11ShaderResourceView* srv = nullptr;
    CHECK(!FaldMakeTypedUintBuffer(nullptr, 8u, &buf, &uav, &srv));
    CHECK(!FaldMakeZonePartBufferSRV(nullptr, 8u, &buf, &uav, &srv));
    CHECK((!buf && !uav && !srv));
    WarpDevice d;
    if (!d.dev) { MESSAGE("WARP unavailable: skipped"); return; }
    CHECK(!FaldMakeTypedUintBuffer(d.dev, 0u, &buf, &uav, &srv));   // no zero-sized buffer, nothing created
    CHECK((!buf && !uav && !srv));

    for (UINT count : { 1u, 97u, (UINT)FaldStarGateWords(2304u) }) {   // 97 = the gate of the 48-zone test panels
        CAPTURE(count);
        REQUIRE(FaldMakeTypedUintBuffer(d.dev, count, &buf, &uav, &srv));
        REQUIRE((buf && uav && srv));
        D3D11_BUFFER_DESC bd; buf->GetDesc(&bd);
        CHECK(bd.ByteWidth == count * 4u); CHECK(bd.Usage == D3D11_USAGE_DEFAULT); CHECK(bd.CPUAccessFlags == 0u);
        CHECK(bd.BindFlags == (UINT)(D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE));
        CHECK(bd.MiscFlags == 0u); CHECK(bd.StructureByteStride == 0u);                // typed, not structured, not raw
        D3D11_UNORDERED_ACCESS_VIEW_DESC ud; uav->GetDesc(&ud);
        CHECK(ud.Format == DXGI_FORMAT_R32_UINT); CHECK(ud.ViewDimension == D3D11_UAV_DIMENSION_BUFFER);
        CHECK(ud.Buffer.FirstElement == 0u); CHECK(ud.Buffer.NumElements == count); CHECK(ud.Buffer.Flags == 0u);
        D3D11_SHADER_RESOURCE_VIEW_DESC vd; srv->GetDesc(&vd);
        CHECK(vd.Format == DXGI_FORMAT_R32_UINT); CHECK(vd.ViewDimension == D3D11_SRV_DIMENSION_BUFFER);
        CHECK(vd.Buffer.FirstElement == 0u); CHECK(vd.Buffer.NumElements == count);
        // the contents: every word zero
        D3D11_BUFFER_DESC sd = {};
        sd.ByteWidth = bd.ByteWidth; sd.Usage = D3D11_USAGE_STAGING; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ID3D11Buffer* st = nullptr;
        REQUIRE(SUCCEEDED(d.dev->CreateBuffer(&sd, nullptr, &st)));
        d.ic->CopyResource(st, buf);
        D3D11_MAPPED_SUBRESOURCE m;
        REQUIRE(SUCCEEDED(d.ic->Map(st, 0, D3D11_MAP_READ, 0, &m)));
        unsigned int nonZero = 0;
        for (UINT i = 0; i < count; i++) if (((const uint32_t*)m.pData)[i] != 0u) nonZero++;
        d.ic->Unmap(st, 0);
        CHECK(nonZero == 0u);
        st->Release();
        FaldSafeRelease(srv); FaldSafeRelease(uav); FaldSafeRelease(buf);
    }

    const UINT records = FaldStarPartRecords(24u, 2u);             // the two-slice test panels: 8 x 3 zones of 80 x 90
    REQUIRE(FaldMakeZonePartBufferSRV(d.dev, records, &buf, &uav, &srv));
    REQUIRE((buf && uav && srv));
    D3D11_BUFFER_DESC bd; buf->GetDesc(&bd);
    CHECK(bd.ByteWidth == records * FALD_ZONE_PART_BYTES); CHECK(bd.StructureByteStride == FALD_ZONE_PART_BYTES);
    CHECK(bd.Usage == D3D11_USAGE_DEFAULT); CHECK(bd.MiscFlags == (UINT)D3D11_RESOURCE_MISC_BUFFER_STRUCTURED);
    CHECK(bd.BindFlags == (UINT)(D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE));
    D3D11_UNORDERED_ACCESS_VIEW_DESC ud; uav->GetDesc(&ud);
    CHECK(ud.Format == DXGI_FORMAT_UNKNOWN); CHECK(ud.ViewDimension == D3D11_UAV_DIMENSION_BUFFER); CHECK(ud.Buffer.NumElements == records);
    D3D11_SHADER_RESOURCE_VIEW_DESC vd; srv->GetDesc(&vd);
    CHECK(vd.Format == DXGI_FORMAT_UNKNOWN); CHECK(vd.ViewDimension == D3D11_SRV_DIMENSION_BUFFER);
    CHECK(vd.Buffer.FirstElement == 0u); CHECK(vd.Buffer.NumElements == records);
    FaldSafeRelease(srv); FaldSafeRelease(uav); FaldSafeRelease(buf);
    // without a view to ask for it stays the write-only buffer FaldMakeZonePartBuffer makes
    REQUIRE(FaldMakeZonePartBufferSRV(d.dev, records, &buf, &uav, nullptr));
    buf->GetDesc(&bd);
    CHECK(bd.BindFlags == (UINT)D3D11_BIND_UNORDERED_ACCESS);
    FaldSafeRelease(uav); FaldSafeRelease(buf);
}

namespace {

float Fp16ToF32_Live(uint16_t bits) {
    const uint32_t s = (bits >> 15) & 1u;
    const uint32_t e = (bits >> 10) & 31u;
    const uint32_t f = bits & 1023u;
    uint32_t out = 0u;
    if (e == 0u) {
        if (f == 0u) out = s << 31;
        else {
            uint32_t m = f;
            int exp = -14;
            while ((m & 0x400u) == 0u) { m <<= 1; exp--; }
            out = (s << 31) | ((uint32_t)(exp + 127) << 23) | ((m & 0x3FFu) << 13);
        }
    } else if (e == 31u) {
        out = (s << 31) | 0x7F800000u | (f << 13);
    } else {
        out = (s << 31) | ((e + 112u) << 23) | (f << 13);
    }
    float v = 0.0f;
    std::memcpy(&v, &out, 4);
    return v;
}

uint16_t F32ToFp16_Live(float v) {
    uint32_t b = 0u;
    std::memcpy(&b, &v, 4);
    const uint32_t sign = (b >> 16) & 0x8000u;
    int exp = (int)((b >> 23) & 0xFFu) - 127 + 15;
    uint32_t mant = b & 0x7FFFFFu;
    if (exp <= 0) {
        if (exp < -10) return (uint16_t)sign;
        mant = (mant | 0x800000u) >> (1 - exp);
        return (uint16_t)(sign | ((mant + 0x1000u) >> 13));
    }
    if (exp >= 31) return (uint16_t)(sign | 0x7C00u);
    uint32_t rounded = mant + 0x1000u;
    if (rounded & 0x800000u) {
        rounded = 0u;
        if (++exp >= 31) return (uint16_t)(sign | 0x7C00u);
    }
    return (uint16_t)(sign | ((uint32_t)exp << 10) | (rounded >> 13));
}

// Emulates a deterministic LUT + 4-px radius deband pass: each output pixel reads clean pixels up to 4 px away,
// so any change inside `dirtyRc` modifies intermediate pixels throughout `dirtyRc` widened by 4 px.
std::vector<uint16_t> MakeDebandedIntermediate4Px(const std::vector<uint16_t>& clean, int W, int H) {
    std::vector<uint16_t> out((size_t)W * H * 4u);
    auto clampX = [W](int x) { return x < 0 ? 0 : (x >= W ? W - 1 : x); };
    auto clampY = [H](int y) { return y < 0 ? 0 : (y >= H ? H - 1 : y); };
    for (int y = 0; y < H; y++) {
        for (int x = 0; x < W; x++) {
            const size_t o = ((size_t)y * W + x) * 4u;
            const size_t iC = o;
            const size_t iL = ((size_t)y * W + clampX(x - 4)) * 4u;
            const size_t iR = ((size_t)y * W + clampX(x + 4)) * 4u;
            const size_t iU = ((size_t)clampY(y - 4) * W + x) * 4u;
            const size_t iD = ((size_t)clampY(y + 4) * W + x) * 4u;
            for (int c = 0; c < 3; c++) {
                const float v = 0.5f * Fp16ToF32_Live(clean[iC + c]) +
                                0.125f * (Fp16ToF32_Live(clean[iL + c]) + Fp16ToF32_Live(clean[iR + c]) +
                                          Fp16ToF32_Live(clean[iU + c]) + Fp16ToF32_Live(clean[iD + c]));
                out[o + c] = F32ToFp16_Live(v);
            }
            out[o + 3] = 0x3C00u;
        }
    }
    return out;
}

void UploadFp16Rect(ID3D11DeviceContext* ic, ID3D11Texture2D* dst, const std::vector<uint16_t>& src,
                    int W, const RECT& rc) {
    D3D11_BOX box = { (UINT)rc.left, (UINT)rc.top, 0u, (UINT)rc.right, (UINT)rc.bottom, 1u };
    const uint16_t* row0 = src.data() + ((size_t)rc.top * W + rc.left) * 4u;
    ic->UpdateSubresource(dst, 0, &box, row0, (UINT)(W * 8), 0);
}

} // namespace

TEST_CASE("FALD live: FaldUpdateClean with debandMargin=4 matches full redraw bit-for-bit across zone boundaries (WARP)") {
    const SwHoldGuard holdGuard;
    g_faldCoreHoldOverride = 0;

    // 16x6 zones of 40x45 px on 640x270 frame (zone boundaries at x = 40, 80, 120... and y = 45, 90...).
    const std::vector<char> panel = FaldSynthPanel(16, 6, 40, 45, 1.3f, 0.9f);
    const std::vector<uint16_t> clean0 = FaldSynthFrame((int)kSwW, (int)kSwH);
    const std::vector<uint16_t> inter0 = MakeDebandedIntermediate4Px(clean0, (int)kSwW, (int)kSwH);

    DwmHookFaldTuning tuning = {};
    tuning.starEven = 0.8f; tuning.starTargetGain = 1.0f; tuning.starKeepNits = 100.0f; tuning.starStrength = 1.0f;
    tuning.starAreaLo = 40.0f; tuning.starAreaHi = 160.0f; tuning.starNbLo = 0.15f; tuning.starNbHi = 0.30f;
    tuning.starReach = 2u; tuning.starEvenReach = 8u;
    constexpr unsigned long long kLutPassKey = 0x444542414E4434ULL;

    struct DirtyCase {
        const char* label;
        RECT dirtyRc;
        float newR;
        float newG;
        float newB;
    };
    const DirtyCase cases[] = {
        // 1. 2 px shy of zone boundary x=80 with tiny dark tweak (drives unchanged -> scissored PIXEL_RECTS draw;
        //    its 4-px deband ring spills across x=80 into zone (2,1) at x=80..81).
        { "near zone boundary (scissored rect ring)", { 72, 50, 78, 70 }, 0.0020f, 0.0020f, 0.0020f },
        // 2. 2 px shy of zone boundary x=80 with bright highlight (dirtyRc itself stays inside zone (1,1),
        //    while its 4-px deband ring spills into zone (2,1) at x=80..81 and moves zone (2,1)'s drive).
        { "near zone boundary (4px ring moves neighbour zone)", { 74, 50, 78, 70 }, 18.0f, 14.0f, 10.0f },
        // 3. Crossing the 4-zone corner at (80, 45).
        { "crossing 4-zone corner (80, 45)", { 78, 43, 83, 48 }, 9.5f, 6.2f, 12.0f },
    };

    for (const DirtyCase& tc : cases) {
        CAPTURE(tc.label);
        std::vector<uint16_t> clean1 = clean0;
        for (LONG y = tc.dirtyRc.top; y < tc.dirtyRc.bottom; y++) {
            for (LONG x = tc.dirtyRc.left; x < tc.dirtyRc.right; x++) {
                const size_t o = ((size_t)y * kSwW + x) * 4u;
                clean1[o + 0] = F32ToFp16_Live(tc.newR);
                clean1[o + 1] = F32ToFp16_Live(tc.newG);
                clean1[o + 2] = F32ToFp16_Live(tc.newB);
                clean1[o + 3] = 0x3C00u;
            }
        }
        const std::vector<uint16_t> inter1 = MakeDebandedIntermediate4Px(clean1, (int)kSwW, (int)kSwH);

        // Reference: fresh full-frame FALD run on clean1 / inter1.
        std::vector<uint8_t> refFull;
        {
            const SwStage refStage(panel);
            SwRig refRig;
            REQUIRE(refRig.ok);
            REQUIRE(FaldLoadPanelFiles(refStage.root.c_str()) == 1);

            refRig.ic->UpdateSubresource(refRig.back, 0, nullptr, clean1.data(), kSwW * 8u, 0);
            FaldMonitor* mRef = FaldAcquire(0, 0, true, kSwW, kSwH, DXGI_FORMAT_R16G16B16A16_FLOAT);
            REQUIRE(mRef != nullptr);
            FaldSetLiveSettings(mRef, 0, 0, false, &tuning, 0, 0, false, FALD_CORE_MODE_C);
            RECT full = { 0, 0, (LONG)kSwW, (LONG)kSwH };
            REQUIRE(FaldUpdateClean(mRef, refRig.back, &full, 1, /*debandMargin=*/4));
            CHECK_FALSE(FaldPlanPartial(mRef, kLutPassKey));
            refRig.ic->UpdateSubresource(FaldIntermediateTexture(mRef), 0, nullptr, inter1.data(), kSwW * 8u, 0);
            REQUIRE(FaldRun(mRef, refRig.backRTV, true, kLutPassKey));
            FaldReturn(mRef);
            refRig.ic->Flush();
            refFull = refRig.ReadBack();
            REQUIRE(refFull.size() == (size_t)kSwW * kSwH * 8u);
        }

        // Partial present with debandMargin = 4:
        // Frame 0 primes full-screen; Frame 1 updates ONLY dirtyRc in backBuffer (leaving Frame 0's corrected
        // output everywhere outside dirtyRc) and updates ONLY dirtyRc widened by 4 px in intermediate.
        std::vector<uint8_t> gotPartial;
        {
            const SwStage stage(panel);
            SwRig rig;
            REQUIRE(rig.ok);
            REQUIRE(FaldLoadPanelFiles(stage.root.c_str()) == 1);

            // Frame 0: full prime + full run
            rig.ic->UpdateSubresource(rig.back, 0, nullptr, clean0.data(), kSwW * 8u, 0);
            FaldMonitor* m0 = FaldAcquire(0, 0, true, kSwW, kSwH, DXGI_FORMAT_R16G16B16A16_FLOAT);
            REQUIRE(m0 != nullptr);
            FaldSetLiveSettings(m0, 0, 0, false, &tuning, 0, 0, false, FALD_CORE_MODE_C);
            RECT full = { 0, 0, (LONG)kSwW, (LONG)kSwH };
            REQUIRE(FaldUpdateClean(m0, rig.back, &full, 1, /*debandMargin=*/4));
            CHECK_FALSE(FaldPlanPartial(m0, kLutPassKey));
            rig.ic->UpdateSubresource(FaldIntermediateTexture(m0), 0, nullptr, inter0.data(), kSwW * 8u, 0);
            REQUIRE(FaldRun(m0, rig.backRTV, true, kLutPassKey));
            FaldReturn(m0);
            rig.ic->Flush();

            // Frame 1: DWM updates ONLY dirtyRc in backBuffer; LUT+deband pass updates ONLY dirtyRc +/- 4 px in interTex.
            UploadFp16Rect(rig.ic, rig.back, clean1, (int)kSwW, tc.dirtyRc);
            FaldMonitor* m1 = FaldAcquire(0, 0, true, kSwW, kSwH, DXGI_FORMAT_R16G16B16A16_FLOAT);
            REQUIRE(m1 != nullptr);
            FaldSetLiveSettings(m1, 0, 0, false, &tuning, 0, 0, false, FALD_CORE_MODE_C);
            REQUIRE(FaldUpdateClean(m1, rig.back, &tc.dirtyRc, 1, /*debandMargin=*/4));
            CHECK(FaldPlanPartial(m1, kLutPassKey));

            const RECT expandedRc = {
                tc.dirtyRc.left > 4 ? tc.dirtyRc.left - 4 : 0,
                tc.dirtyRc.top > 4 ? tc.dirtyRc.top - 4 : 0,
                tc.dirtyRc.right + 4 < (LONG)kSwW ? tc.dirtyRc.right + 4 : (LONG)kSwW,
                tc.dirtyRc.bottom + 4 < (LONG)kSwH ? tc.dirtyRc.bottom + 4 : (LONG)kSwH,
            };
            UploadFp16Rect(rig.ic, FaldIntermediateTexture(m1), inter1, (int)kSwW, expandedRc);
            REQUIRE(FaldRun(m1, rig.backRTV, true, kLutPassKey));
            CHECK(FaldTestLastPartial(m1));
            FaldReturn(m1);
            rig.ic->Flush();
            gotPartial = rig.ReadBack();
            REQUIRE(gotPartial.size() == refFull.size());
        }

        size_t stalePixels = 0u;
        for (size_t px = 0; px < (size_t)kSwW * kSwH; px++) {
            if (std::memcmp(gotPartial.data() + px * 8u, refFull.data() + px * 8u, 8u) != 0)
                stalePixels++;
        }
        CHECK(stalePixels == 0u);
    }
}

TEST_CASE("FALD live: FaldMarkStale and g_stalePending are honored when borrowing an entry") {
    const SwHoldGuard holdGuard;
    g_faldCoreHoldOverride = 0;

    const std::vector<char> panel = FaldSynthPanel(8, 6, 80, 45, 1.3f, 0.9f);
    const std::vector<uint16_t> frame = FaldSynthFrame((int)kSwW, (int)kSwH);
    const SwStage stage(panel);
    SwRig rig;
    REQUIRE(rig.ok);
    REQUIRE(FaldLoadPanelFiles(stage.root.c_str()) == 1);
    rig.ic->UpdateSubresource(rig.back, 0, nullptr, frame.data(), kSwW * 8u, 0);

    const RECT fullRc = { 0, 0, (LONG)kSwW, (LONG)kSwH };
    const RECT smallRc = { 16, 16, 48, 48 };

    auto primeEntry = [&]() {
        FaldMonitor* m = FaldAcquire(0, 0, true, kSwW, kSwH, DXGI_FORMAT_R16G16B16A16_FLOAT);
        REQUIRE(m != nullptr);
        REQUIRE(FaldUpdateClean(m, rig.back, &fullRc, 1));
        REQUIRE(FaldUpdateClean(m, rig.back, &smallRc, 1));
        FaldReturn(m);
    };

    // 1. FaldMarkStale while an entry is borrowed sets g_stalePending; a concurrent FaldAcquire while still
    //    borrowed MUST honor g_stalePending and return nullptr (never handing out a still-primed entry), and
    //    after FaldReturn the next FaldAcquire applies g_stalePending and resets primed to false.
    primeEntry();
    {
        FaldMonitor* mHeld = FaldAcquire(0, 0, true, kSwW, kSwH, DXGI_FORMAT_R16G16B16A16_FLOAT);
        REQUIRE(mHeld != nullptr);

        FaldMarkStale(0, 0); // mHeld is borrowed -> EntryClaim fails -> sets g_stalePending

        // BorrowFreshEntry MUST refuse a second borrow while g_stalePending is pending!
        CHECK(FaldAcquire(0, 0, true, kSwW, kSwH, DXGI_FORMAT_R16G16B16A16_FLOAT) == nullptr);

        FaldReturn(mHeld);

        // Next acquire applies g_stalePending (CoverReset -> primed = false) before returning the entry.
        FaldMonitor* mAfter = FaldAcquire(0, 0, true, kSwW, kSwH, DXGI_FORMAT_R16G16B16A16_FLOAT);
        REQUIRE(mAfter != nullptr);
        CHECK_FALSE(FaldUpdateClean(mAfter, rig.back, &smallRc, 1));
        FaldReturn(mAfter);
    }

    // 2. FaldMarkAllStale sets g_stalePending directly without taking g_panelsLock; verify BorrowFreshEntry
    //    refuses a concurrent borrow while g_stalePending is set, and next unborrowed acquire resets primed.
    primeEntry();
    {
        FaldMonitor* mHeld = FaldAcquire(0, 0, true, kSwW, kSwH, DXGI_FORMAT_R16G16B16A16_FLOAT);
        REQUIRE(mHeld != nullptr);

        FaldMarkAllStale();
        CHECK(FaldAcquire(0, 0, true, kSwW, kSwH, DXGI_FORMAT_R16G16B16A16_FLOAT) == nullptr);

        FaldReturn(mHeld);

        FaldMonitor* mAfter = FaldAcquire(0, 0, true, kSwW, kSwH, DXGI_FORMAT_R16G16B16A16_FLOAT);
        REQUIRE(mAfter != nullptr);
        CHECK_FALSE(FaldUpdateClean(mAfter, rig.back, &smallRc, 1));
        FaldReturn(mAfter);
    }

    // 3. Contended g_panelsLock race (FaldTestDeliver holding g_panelsLock vs FaldMarkAllStale + FaldAcquire):
    //    even on the !lock.owned() try-lock fallback path, an entry with g_stalePending MUST never be borrowed as primed.
    {
        std::atomic<bool> stopDeliver{ false };
        unsigned int gen = 100u;
        std::thread deliverer([&] {
            while (!stopDeliver.load(std::memory_order_relaxed)) {
                FaldTestDeliver(0, 0, true, gen++, panel.data(), panel.size());
                std::this_thread::yield();
            }
        });

        int staleLeaks = 0;
        for (int iter = 0; iter < 60; iter++) {
            if (FaldMonitor* mp = FaldAcquire(0, 0, true, kSwW, kSwH, DXGI_FORMAT_R16G16B16A16_FLOAT)) {
                FaldUpdateClean(mp, rig.back, &fullRc, 1);
                FaldReturn(mp);
            }
            FaldMarkAllStale();
            if (FaldMonitor* mGot = FaldAcquire(0, 0, true, kSwW, kSwH, DXGI_FORMAT_R16G16B16A16_FLOAT)) {
                if (FaldUpdateClean(mGot, rig.back, &smallRc, 1))
                    staleLeaks++;
                FaldReturn(mGot);
            }
        }

        stopDeliver.store(true, std::memory_order_relaxed);
        deliverer.join();
        CHECK(staleLeaks == 0);
    }
}

// Host-side HookFaldPanelInfo / HookConvHintMemo regressions (dwm_inject.cpp):
// 1. Re-injection destroys HookFaldPanel entries while g_hookConvHints survives: a host-wide monotonic infoEpoch
//    guarantees staging a different panel file B at the same (left, top, hdr) never reuses file A's cached starFacts.
// 2. Ingested -> BUILD_FAILED reverts to baseInfo (last staged or APPLIED file), never to the unbuilt INGESTED file.
extern void DwmHookTestResetPanels();
extern void DwmHookTestStagePanelBytes(int left, int top, bool hdr, const std::wstring& path, const void* data, size_t bytes);
extern void DwmHookTestSendPanelBytes(int left, int top, bool hdr, const std::wstring& path, uint32_t gen, const void* data, size_t bytes);
extern void DwmHookTestStepPanelVerdict(int left, int top, bool hdr, uint32_t ackGen, uint32_t ackStatus);
extern FaldStarPanelFacts DwmHookTestMemoStarFacts(int left, int top, bool hdr);

TEST_CASE("FALD hook panel info memo: re-injection refreshes starFacts and BUILD_FAILED reverts to baseInfo") {
    auto makeImg = [](uint32_t cols, uint32_t rows, uint32_t cw, uint32_t ch, float white, float area0) {
        std::vector<char> b = PanelImage(3, false, 1.0f, 32);
        std::memcpy(b.data() + 1 * 4, &cols, 4);
        std::memcpy(b.data() + 2 * 4, &rows, 4);
        std::memcpy(b.data() + 4 * 4, &cw, 4);
        std::memcpy(b.data() + 5 * 4, &ch, 4);
        std::memcpy(b.data() + 13 * 4, &white, 4);
        std::memcpy(b.data() + 15 * 4, &area0, 4);
        return b;
    };
    const std::vector<char> panelA = makeImg(16, 9, 240, 240, 1000.0f, 18000.0f);   // 16x9 IPS TV: 160/640, evenReach 2
    const std::vector<char> panelB = makeImg(96, 54, 40, 40, 1600.0f, 300.0f);      // 96x54 dense: 27/107, evenReach 12
    const std::vector<char> panelC = makeImg(48, 48, 80, 45, 1842.0f, 1150.0f);     // 48x48 PA32:  40/160, evenReach 8
    constexpr int kPos = 9100;   // synthetic position outside any real monitor

    struct Cleanup { ~Cleanup() { DwmHookTestResetPanels(); } } cleanup;

    // 1. Re-injection at the same position with a different panel file must refresh the surviving memo.
    DwmHookTestResetPanels();
    DwmHookTestStagePanelBytes(kPos, 0, true, L"panel_a.bin", panelA.data(), panelA.size());
    const FaldStarPanelFacts fA = DwmHookTestMemoStarFacts(kPos, 0, true);
    REQUIRE(fA.valid);
    CHECK(fA.cols == 16u);
    CHECK(FaldStarfieldResolve(fA).areaHi == doctest::Approx(640.0f));

    DwmHookTestResetPanels();   // simulates re-injection (g_hookConvHints survives!)
    DwmHookTestStagePanelBytes(kPos, 0, true, L"panel_b.bin", panelB.data(), panelB.size());
    const FaldStarPanelFacts fB = DwmHookTestMemoStarFacts(kPos, 0, true);
    REQUIRE(fB.valid);
    CHECK(fB.cols == 96u);
    CHECK(FaldStarfieldResolve(fB).areaHi == doctest::Approx(107.0f));

    // 2. Stage A -> Send B -> INGESTED -> BUILD_FAILED must revert starFacts to baseInfo (A), not stay on B.
    DwmHookTestResetPanels();
    DwmHookTestStagePanelBytes(kPos, 0, true, L"panel_a.bin", panelA.data(), panelA.size());
    CHECK(DwmHookTestMemoStarFacts(kPos, 0, true).cols == 16u);
    DwmHookTestSendPanelBytes(kPos, 0, true, L"panel_b.bin", 1u, panelB.data(), panelB.size());
    CHECK(DwmHookTestMemoStarFacts(kPos, 0, true).cols == 96u);
    DwmHookTestStepPanelVerdict(kPos, 0, true, 1u, DWM_HOOK_FALD_PANEL_ACK_INGESTED);
    CHECK(DwmHookTestMemoStarFacts(kPos, 0, true).cols == 96u);
    DwmHookTestStepPanelVerdict(kPos, 0, true, 1u, DWM_HOOK_FALD_PANEL_ACK_BUILD_FAILED);
    CHECK(DwmHookTestMemoStarFacts(kPos, 0, true).cols == 16u);

    // 3. APPLIED advances baseInfo: Stage A -> Send B -> INGESTED -> APPLIED -> Send C -> INGESTED -> BUILD_FAILED reverts to B.
    DwmHookTestSendPanelBytes(kPos, 0, true, L"panel_b.bin", 2u, panelB.data(), panelB.size());
    DwmHookTestStepPanelVerdict(kPos, 0, true, 2u, DWM_HOOK_FALD_PANEL_ACK_INGESTED);
    DwmHookTestStepPanelVerdict(kPos, 0, true, 2u, DWM_HOOK_FALD_PANEL_ACK_APPLIED);
    CHECK(DwmHookTestMemoStarFacts(kPos, 0, true).cols == 96u);
    DwmHookTestSendPanelBytes(kPos, 0, true, L"panel_c.bin", 3u, panelC.data(), panelC.size());
    DwmHookTestStepPanelVerdict(kPos, 0, true, 3u, DWM_HOOK_FALD_PANEL_ACK_INGESTED);
    CHECK(DwmHookTestMemoStarFacts(kPos, 0, true).cols == 48u);
    DwmHookTestStepPanelVerdict(kPos, 0, true, 3u, DWM_HOOK_FALD_PANEL_ACK_BUILD_FAILED);
    CHECK(DwmHookTestMemoStarFacts(kPos, 0, true).cols == 96u);
}
