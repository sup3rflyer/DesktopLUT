#include "doctest.h"
#include "ini_file.h"
#include "settings.h"
#include "actions/actions.h"
#include "globals.h"
#include "monitor_identity.h"
#include "processing.h"
#include "dwm_inject.h"   // DwmHookMonitorLUT
#include "fald.h"    // the FALD constants (shared/fald_temporal.h, shared/fald_core_mode.h)
#include <cstdio>
#include <cmath>
#include <fstream>
#include <cwctype>
#include <memory>
#include <string>
#include <vector>

// Helper to create a temp INI file and clean up
struct TempIni {
    std::wstring path;
    TempIni() {
        wchar_t tmp[MAX_PATH];
        GetTempPathW(MAX_PATH, tmp);
        path = std::wstring(tmp) + L"desktoplut_test_" + std::to_wstring(GetCurrentProcessId()) + L".ini";   // per run
    }
    ~TempIni() {
        _wremove(path.c_str());
    }
    const wchar_t* c_str() const { return path.c_str(); }
};

// ASCII only: key names for CAPTURE.
static std::string Narrow(const wchar_t* w) {
    std::string s;
    for (; *w; w++) s.push_back((char)*w);
    return s;
}

// ============================================================================
// Boolean Parsing
// ============================================================================

TEST_CASE("Bool: true values") {
    TempIni ini;

    WritePrivateProfileStringW(L"Test", L"val_true", L"true", ini.c_str());
    WritePrivateProfileStringW(L"Test", L"val_1", L"1", ini.c_str());
    WritePrivateProfileStringW(L"Test", L"val_yes", L"yes", ini.c_str());
    WritePrivateProfileStringW(L"Test", L"val_TRUE", L"TRUE", ini.c_str());

    CHECK(GetPrivateProfileBool(L"Test", L"val_true", false, ini.c_str()) == true);
    CHECK(GetPrivateProfileBool(L"Test", L"val_1", false, ini.c_str()) == true);
    CHECK(GetPrivateProfileBool(L"Test", L"val_yes", false, ini.c_str()) == true);
    CHECK(GetPrivateProfileBool(L"Test", L"val_TRUE", false, ini.c_str()) == true);
}

TEST_CASE("Bool: false values") {
    TempIni ini;

    WritePrivateProfileStringW(L"Test", L"val_false", L"false", ini.c_str());
    WritePrivateProfileStringW(L"Test", L"val_0", L"0", ini.c_str());
    WritePrivateProfileStringW(L"Test", L"val_no", L"no", ini.c_str());
    WritePrivateProfileStringW(L"Test", L"val_False", L"False", ini.c_str());

    CHECK(GetPrivateProfileBool(L"Test", L"val_false", true, ini.c_str()) == false);
    CHECK(GetPrivateProfileBool(L"Test", L"val_0", true, ini.c_str()) == false);
    CHECK(GetPrivateProfileBool(L"Test", L"val_no", true, ini.c_str()) == false);
    CHECK(GetPrivateProfileBool(L"Test", L"val_False", true, ini.c_str()) == false);
}

TEST_CASE("Bool: missing key returns default") {
    TempIni ini;
    CHECK(GetPrivateProfileBool(L"Test", L"missing", true, ini.c_str()) == true);
    CHECK(GetPrivateProfileBool(L"Test", L"missing", false, ini.c_str()) == false);
}

TEST_CASE("Bool: empty value returns default") {
    TempIni ini;
    WritePrivateProfileStringW(L"Test", L"empty", L"", ini.c_str());
    CHECK(GetPrivateProfileBool(L"Test", L"empty", true, ini.c_str()) == true);
}

// ============================================================================
// Whitelist Parsing
// ============================================================================

TEST_CASE("Whitelist: basic CSV") {
    std::vector<std::wstring> out;
    ParseWhitelistString(L"mpv, chrome, firefox", out);
    REQUIRE(out.size() == 3);
    CHECK(out[0] == L"mpv");
    CHECK(out[1] == L"chrome");
    CHECK(out[2] == L"firefox");
}

TEST_CASE("Whitelist: semicolon separator") {
    std::vector<std::wstring> out;
    ParseWhitelistString(L"mpv; chrome; firefox", out);
    REQUIRE(out.size() == 3);
    CHECK(out[0] == L"mpv");
    CHECK(out[1] == L"chrome");
    CHECK(out[2] == L"firefox");
}

TEST_CASE("Whitelist: mixed separators") {
    std::vector<std::wstring> out;
    ParseWhitelistString(L"mpv, chrome; firefox", out);
    REQUIRE(out.size() == 3);
}

TEST_CASE("Whitelist: uppercase and .exe stripped") {
    std::vector<std::wstring> out;
    ParseWhitelistString(L"MPV.exe; Chrome.EXE", out);
    REQUIRE(out.size() == 2);
    CHECK(out[0] == L"mpv");
    CHECK(out[1] == L"chrome");
}

TEST_CASE("Whitelist: whitespace trimming") {
    std::vector<std::wstring> out;
    ParseWhitelistString(L"  mpv  ,  chrome  ", out);
    REQUIRE(out.size() == 2);
    CHECK(out[0] == L"mpv");
    CHECK(out[1] == L"chrome");
}

TEST_CASE("Whitelist: empty string") {
    std::vector<std::wstring> out;
    ParseWhitelistString(L"", out);
    CHECK(out.empty());
}

TEST_CASE("Whitelist: trailing separator") {
    std::vector<std::wstring> out;
    ParseWhitelistString(L"mpv,", out);
    REQUIRE(out.size() == 1);
    CHECK(out[0] == L"mpv");
}

TEST_CASE("Whitelist: multiple separators") {
    std::vector<std::wstring> out;
    ParseWhitelistString(L"a,,b", out);
    REQUIRE(out.size() == 2);
    CHECK(out[0] == L"a");
    CHECK(out[1] == L"b");
}

TEST_CASE("Whitelist: only whitespace") {
    std::vector<std::wstring> out;
    ParseWhitelistString(L"  ,  ,  ", out);
    CHECK(out.empty());
}

TEST_CASE("Whitelist: single item") {
    std::vector<std::wstring> out;
    ParseWhitelistString(L"notepad", out);
    REQUIRE(out.size() == 1);
    CHECK(out[0] == L"notepad");
}

TEST_CASE("Whitelist: .exe only not stripped (4 chars, needs >4)") {
    std::vector<std::wstring> out;
    ParseWhitelistString(L".exe", out);
    // ".exe" is exactly 4 chars, stripping requires size() > 4
    // So ".exe" stays as ".exe" (lowercased)
    REQUIRE(out.size() == 1);
    CHECK(out[0] == L".exe");
}

TEST_CASE("Whitelist: one exe per line (CR/LF from the multi-line editor) separates entries") {
    std::vector<std::wstring> out;
    ParseWhitelistString(L"mpv.exe\r\nmpvnet.exe\r\n\r\nWindows Terminal.exe\nvlc", out);
    REQUIRE(out.size() == 4);
    CHECK(out[0] == L"mpv");
    CHECK(out[1] == L"mpvnet");
    CHECK(out[2] == L"windows terminal");   // spaces inside a name are kept
    CHECK(out[3] == L"vlc");
}

TEST_CASE("Whitelist: normalised to one INI-safe line, as typed") {
    CHECK(NormalizeWhitelistRaw(L"mpv.exe\r\nMPVnet.exe ;  \r\n, Windows Terminal.exe\n") ==
          L"mpv.exe, MPVnet.exe, Windows Terminal.exe");
    CHECK(NormalizeWhitelistRaw(L"") == L"");
    CHECK(NormalizeWhitelistRaw(L" \r\n ,; ") == L"");
    std::vector<std::wstring> a, b;
    const std::wstring raw = L"mpv.exe\r\nvlc";
    ParseWhitelistString(raw, a);
    ParseWhitelistString(NormalizeWhitelistRaw(raw), b);
    CHECK(a == b);
}

TEST_CASE("Whitelist: a.exe stripped to 'a'") {
    std::vector<std::wstring> out;
    ParseWhitelistString(L"a.exe", out);
    REQUIRE(out.size() == 1);
    CHECK(out[0] == L"a");
}

// ============================================================================
// Tonemap Curve Enum
// ============================================================================

TEST_CASE("Tonemap: enum to string") {
    CHECK(std::wstring(TonemapCurveToString(TonemapCurve::BT2390)) == L"BT2390");
    CHECK(std::wstring(TonemapCurveToString(TonemapCurve::SoftClip)) == L"SoftClip");
    CHECK(std::wstring(TonemapCurveToString(TonemapCurve::Reinhard)) == L"Reinhard");
    CHECK(std::wstring(TonemapCurveToString(TonemapCurve::BT2446A)) == L"BT2446A");
    CHECK(std::wstring(TonemapCurveToString(TonemapCurve::HardClip)) == L"HardClip");
}

TEST_CASE("Tonemap: string to enum") {
    CHECK(StringToTonemapCurve(L"BT2390") == TonemapCurve::BT2390);
    CHECK(StringToTonemapCurve(L"SoftClip") == TonemapCurve::SoftClip);
    CHECK(StringToTonemapCurve(L"Reinhard") == TonemapCurve::Reinhard);
    CHECK(StringToTonemapCurve(L"BT2446A") == TonemapCurve::BT2446A);
    CHECK(StringToTonemapCurve(L"HardClip") == TonemapCurve::HardClip);
}

TEST_CASE("Tonemap: unknown string defaults to BT2390") {
    CHECK(StringToTonemapCurve(L"InvalidCurve") == TonemapCurve::BT2390);
}

TEST_CASE("Tonemap: all 5 curves round-trip") {
    TonemapCurve curves[] = {
        TonemapCurve::BT2390, TonemapCurve::SoftClip, TonemapCurve::Reinhard,
        TonemapCurve::BT2446A, TonemapCurve::HardClip
    };
    for (auto c : curves) {
        CHECK(StringToTonemapCurve(TonemapCurveToString(c)) == c);
    }
}

// ============================================================================
// Color Correction Settings Round-Trip
// Primaries, grayscale, WB, and desktop gamma moved to MHC settings on this branch.
// CC only persists tonemapping (HDR) — everything else loads as defaults.
// ============================================================================

TEST_CASE("CC settings: SDR saves and loads no-ops (tonemapping only branch)") {
    TempIni ini;
    ColorCorrectionSettings original;
    original.primariesEnabled = true;       // should NOT persist
    original.grayscale.enabled = true;      // should NOT persist
    original.grayscale.use24Gamma = true;   // should NOT persist

    SaveColorCorrectionSettings(L"TestMon", L"SDR_", original, ini.c_str());

    ColorCorrectionSettings loaded;
    LoadColorCorrectionSettings(L"TestMon", L"SDR_", loaded, ini.c_str());

    // Primaries and grayscale are in MHC now — defaults come back
    CHECK(loaded.primariesEnabled == false);
    CHECK(loaded.grayscale.enabled == false);
    CHECK(loaded.grayscale.use24Gamma == false);
}

TEST_CASE("CC settings: HDR tonemap round-trip") {
    TempIni ini;
    ColorCorrectionSettings original;
    original.grayscale.pointCount = 20;
    original.grayscale.initLinearPQ();
    original.tonemap.enabled = true;
    original.tonemap.curve = TonemapCurve::SoftClip;
    original.tonemap.sourcePeakNits = 4000.0f;
    original.tonemap.targetPeakNits = 1000.0f;
    original.tonemap.dynamicPeak = true;

    SaveColorCorrectionSettings(L"TestMon", L"HDR_", original, ini.c_str());

    ColorCorrectionSettings loaded;
    LoadColorCorrectionSettings(L"TestMon", L"HDR_", loaded, ini.c_str());

    CHECK(loaded.tonemap.enabled == true);
    CHECK(loaded.tonemap.curve == TonemapCurve::SoftClip);
    CHECK(loaded.tonemap.sourcePeakNits == doctest::Approx(4000.0f).epsilon(0.001));
    CHECK(loaded.tonemap.targetPeakNits == doctest::Approx(1000.0f).epsilon(0.001));
    CHECK(loaded.tonemap.dynamicPeak == true);
}

TEST_CASE("CC settings: FALD layer round-trips per mode (SDR under ACM and HDR)") {
    for (const wchar_t* prefix : { L"SDR_", L"HDR_" }) {
        TempIni ini;
        ColorCorrectionSettings original;
        original.fald.enabled = true;
        original.fald.paramsPath = L"C:\\panels\\pa32ucxr_sdr_fald_panel.bin";
        original.fald.pedMode = 1;
        original.fald.debugMode = 4;    // runtime only: must NOT persist
        original.fald.temporalMode = FALD_TEMPORAL_PANEL;   // LED lag (the panel clock): persisted
        original.fald.clockClosure = 0.65f;  // panel clock (temporal mode 3, 2026-09-20, work guide C13): persisted
        original.fald.clockParity = 1;
        original.fald.star.enabled = true;   // starfield balancing (2026-09-19, work guide S1): persisted
        original.fald.star.autoTune = prefix[0] == L'H';   // STAR TUNING: either way, with the same numbers stored
        original.fald.star.even = 0.75f; original.fald.star.targetGain = 0.8f;
        original.fald.star.targetSigma = 1.75f; original.fald.star.keepNits = 60.0f;
        original.fald.star.evenReach = 5; original.fald.star.capNits = 400.0f; original.fald.star.strength = 0.5f;
        original.fald.star.areaLo = 30.0f; original.fald.star.areaHi = 200.0f; original.fald.star.peakHi = 900.0f;
        original.fald.star.reach = 3; original.fald.star.nbLo = 0.1f; original.fald.star.nbHi = 0.4f;
        SaveColorCorrectionSettings(L"TestMon", prefix, original, ini.c_str());
        // The FALD view is never written: a restart always starts on the corrected picture (no key names it).
        {
            std::vector<wchar_t> sec(1 << 16);
            GetPrivateProfileSectionW(L"TestMon", sec.data(), (DWORD)sec.size(), ini.c_str());
            int keys = 0;
            for (const wchar_t* kv = sec.data(); *kv; kv += wcslen(kv) + 1, keys++) {
                const std::wstring line = kv;
                CHECK(line.find(L"Debug") == std::wstring::npos);
                CHECK(line.find(L"View") == std::wstring::npos);
            }
            CHECK(keys > 10);   // the section was written (the check above saw real keys)
        }

        ColorCorrectionSettings loaded;
        LoadColorCorrectionSettings(L"TestMon", prefix, loaded, ini.c_str());
        CHECK(loaded.fald.enabled == true);
        CHECK(loaded.fald.paramsPath == L"C:\\panels\\pa32ucxr_sdr_fald_panel.bin");
        CHECK(loaded.fald.pedMode == 1u);
        CHECK(loaded.fald.debugMode == 0u);
        CHECK(loaded.fald.temporalMode == FALD_TEMPORAL_PANEL);
        CHECK(loaded.fald.clockClosure == doctest::Approx(0.65f).epsilon(1e-4));
        CHECK(loaded.fald.clockParity == 1);
        CHECK(loaded.fald.star.enabled);
        CHECK(loaded.fald.star.autoTune == original.fald.star.autoTune);
        CHECK(loaded.fald.star.even == doctest::Approx(0.75f).epsilon(1e-4));
        CHECK(loaded.fald.star.targetGain == doctest::Approx(0.8f).epsilon(1e-4));
        CHECK(loaded.fald.star.targetSigma == doctest::Approx(1.75f).epsilon(1e-4));
        CHECK(loaded.fald.star.keepNits == doctest::Approx(60.0f).epsilon(1e-4));
        CHECK(loaded.fald.star.evenReach == 5u);
        CHECK(loaded.fald.star.capNits == doctest::Approx(400.0f).epsilon(1e-4));
        CHECK(loaded.fald.star.strength == doctest::Approx(0.5f).epsilon(1e-4));
        CHECK(loaded.fald.star.areaLo == doctest::Approx(30.0f).epsilon(1e-4));
        CHECK(loaded.fald.star.areaHi == doctest::Approx(200.0f).epsilon(1e-4));
        CHECK(loaded.fald.star.peakHi == doctest::Approx(900.0f).epsilon(1e-4));
        CHECK(loaded.fald.star.reach == 3u);
        CHECK(loaded.fald.star.nbLo == doctest::Approx(0.1f).epsilon(1e-4));
        CHECK(loaded.fald.star.nbHi == doctest::Approx(0.4f).epsilon(1e-4));
        CHECK(loaded.fald.coreMode == FALD_CORE_MODE_KC5);   // the core is not persisted: always the default
    }
    // a fresh INI (no keys) = the filter OFF; out-of-range values are clamped, an unknown mode is OFF
    {
        TempIni ini;
        ColorCorrectionSettings fresh;
        LoadColorCorrectionSettings(L"TestMon", L"SDR_", fresh, ini.c_str());
        CHECK(fresh.fald.temporalMode == 0u);
        CHECK(fresh.fald.clockClosure == FALD_CLOCK_CLOSURE_DEFAULT);   // panel clock: 0.72, parity unknown
        CHECK(fresh.fald.clockParity == -1);
        CHECK(fresh.fald.coreMode == FALD_CORE_MODE_KC5);
        WritePrivateProfileStringW(L"TestMon", L"SDR_FaldTemporalClosure", L"3.5", ini.c_str());
        WritePrivateProfileStringW(L"TestMon", L"SDR_FaldTemporalParity", L"4", ini.c_str());
        WritePrivateProfileStringW(L"TestMon", L"SDR_FaldTemporalMode", L"7", ini.c_str());
        ColorCorrectionSettings clamped;
        LoadColorCorrectionSettings(L"TestMon", L"SDR_", clamped, ini.c_str());
        CHECK(clamped.fald.temporalMode == 0u);
        CHECK(clamped.fald.clockClosure == FALD_CLOCK_CLOSURE_MAX);
        CHECK(clamped.fald.clockParity == -1);                          // an unknown parity value = unknown
        // mode 3 (panel clock) is a valid persisted mode; closure below the range is clamped up, parity -1 / 0 survive
        WritePrivateProfileStringW(L"TestMon", L"SDR_FaldTemporalMode", L"3", ini.c_str());
        WritePrivateProfileStringW(L"TestMon", L"SDR_FaldTemporalClosure", L"0.01", ini.c_str());
        WritePrivateProfileStringW(L"TestMon", L"SDR_FaldTemporalParity", L"0", ini.c_str());
        ColorCorrectionSettings panelClock;
        LoadColorCorrectionSettings(L"TestMon", L"SDR_", panelClock, ini.c_str());
        CHECK(panelClock.fald.temporalMode == FALD_TEMPORAL_PANEL);
        CHECK(panelClock.fald.clockClosure == FALD_CLOCK_CLOSURE_MIN);
        CHECK(panelClock.fald.clockParity == 0);
        panelClock.fald.clockParity = -1;                               // the default parity round-trips as "-1"
        SaveColorCorrectionSettings(L"TestMon", L"SDR_", panelClock, ini.c_str());
        ColorCorrectionSettings panelClock2;
        LoadColorCorrectionSettings(L"TestMon", L"SDR_", panelClock2, ini.c_str());
        CHECK(panelClock2.fald.temporalMode == FALD_TEMPORAL_PANEL);
        CHECK(panelClock2.fald.clockParity == -1);
        // an empty or garbage parity is UNKNOWN (-1), never 0 (a known parity)
        for (const wchar_t* bad : { L"", L"abc", L"1x", L"2", L"0.5" }) {
            WritePrivateProfileStringW(L"TestMon", L"SDR_FaldTemporalParity", bad, ini.c_str());
            ColorCorrectionSettings garbage;
            LoadColorCorrectionSettings(L"TestMon", L"SDR_", garbage, ini.c_str());
            CHECK(garbage.fald.clockParity == -1);
        }
        WritePrivateProfileStringW(L"TestMon", L"SDR_FaldTemporalParity", L" 1", ini.c_str());
        ColorCorrectionSettings spaced;
        LoadColorCorrectionSettings(L"TestMon", L"SDR_", spaced, ini.c_str());
        CHECK(spaced.fald.clockParity == 1);
        for (const wchar_t* gone : { L"-2" }) {                         // the removed plain-mean test value: unknown
            WritePrivateProfileStringW(L"TestMon", L"SDR_FaldTemporalParity", gone, ini.c_str());
            ColorCorrectionSettings mean;
            LoadColorCorrectionSettings(L"TestMon", L"SDR_", mean, ini.c_str());
            CHECK(mean.fald.clockParity == -1);
        }
        // starfield balancing: a fresh INI = OFF with the reference defaults; out-of-range values are clamped
        CHECK_FALSE(fresh.fald.star.enabled);
        CHECK(fresh.fald.star.autoTune);                                // nothing was ever moved: AUTO
        CHECK(fresh.fald.star.even == doctest::Approx(0.8f));
        CHECK(fresh.fald.star.targetSigma == 0.0f);
        CHECK(fresh.fald.star.keepNits == 100.0f);
        CHECK(fresh.fald.star.evenReach == 8u);
        CHECK(fresh.fald.star.reach == 2u);
        CHECK(fresh.fald.star.areaLo == 40.0f);
        CHECK(fresh.fald.star.areaHi == 160.0f);
        CHECK(fresh.fald.star.nbLo == doctest::Approx(0.15f));
        CHECK(fresh.fald.star.nbHi == doctest::Approx(0.30f));
        WritePrivateProfileStringW(L"TestMon", L"SDR_FaldStarfield", L"1", ini.c_str());
        WritePrivateProfileStringW(L"TestMon", L"SDR_FaldStarEven", L"4", ini.c_str());
        WritePrivateProfileStringW(L"TestMon", L"SDR_FaldStarTargetGain", L"0.001", ini.c_str());
        WritePrivateProfileStringW(L"TestMon", L"SDR_FaldStarTargetSigma", L"7.5", ini.c_str());
        WritePrivateProfileStringW(L"TestMon", L"SDR_FaldStarEvenReach", L"50", ini.c_str());
        WritePrivateProfileStringW(L"TestMon", L"SDR_FaldStarReach", L"-2", ini.c_str());
        WritePrivateProfileStringW(L"TestMon", L"SDR_FaldStarAreaLo", L"300", ini.c_str());
        WritePrivateProfileStringW(L"TestMon", L"SDR_FaldStarAreaHi", L"100", ini.c_str());
        ColorCorrectionSettings starClamped;
        LoadColorCorrectionSettings(L"TestMon", L"SDR_", starClamped, ini.c_str());
        CHECK(starClamped.fald.star.enabled);
        CHECK(starClamped.fald.star.even == 1.0f);
        CHECK(starClamped.fald.star.targetGain == doctest::Approx(0.05f));
        CHECK(starClamped.fald.star.targetSigma == 4.0f);
        CHECK(starClamped.fald.star.evenReach == FALD_STAR_EVEN_REACH_MAX);
        CHECK(starClamped.fald.star.reach == 0u);
        CHECK(starClamped.fald.star.areaLo == 300.0f);
        CHECK(starClamped.fald.star.areaHi == 300.0f);
        // the glow fill's keys (work guide S2, removed 2026-10-07) and the starfield's lift (retired 2026-10-26): an old
        // INI's keys are ignored and a save deletes them
        for (const wchar_t* k : { L"HDR_FaldGlowFill", L"HDR_FaldGlowStrength", L"HDR_FaldGlowReach", L"HDR_FaldGlowCapNits", L"HDR_FaldStarLift" })
            WritePrivateProfileStringW(L"TestMon", k, L"1", ini.c_str());
        ColorCorrectionSettings oldIni;
        LoadColorCorrectionSettings(L"TestMon", L"HDR_", oldIni, ini.c_str());
        SaveColorCorrectionSettings(L"TestMon", L"HDR_", oldIni, ini.c_str());
        for (const wchar_t* k : { L"HDR_FaldGlowFill", L"HDR_FaldGlowStrength", L"HDR_FaldGlowReach", L"HDR_FaldGlowCapNits", L"HDR_FaldStarLift" }) {
            wchar_t left[8] = {};
            CHECK(GetPrivateProfileStringW(L"TestMon", k, L"", left, 8, ini.c_str()) == 0u);
        }
    }
    // the two modes are independent keys: an SDR save never touches the HDR slot
    TempIni ini;
    ColorCorrectionSettings sdr, hdr;
    sdr.fald.enabled = true; sdr.fald.paramsPath = L"sdr.bin";
    SaveColorCorrectionSettings(L"TestMon", L"SDR_", sdr, ini.c_str());
    SaveColorCorrectionSettings(L"TestMon", L"HDR_", hdr, ini.c_str());
    ColorCorrectionSettings loadedSdr, loadedHdr;
    LoadColorCorrectionSettings(L"TestMon", L"SDR_", loadedSdr, ini.c_str());
    LoadColorCorrectionSettings(L"TestMon", L"HDR_", loadedHdr, ini.c_str());
    CHECK(loadedSdr.fald.enabled == true);
    CHECK(loadedHdr.fald.enabled == false);
    CHECK(loadedHdr.fald.paramsPath.empty());
}


// STAR TUNING (<mode>_FaldStarAuto, 1 = AUTO / 0 = CUSTOM, 2026-12-16). An INI from before the key: AUTO only when none of
// the five numbers AUTO governs was ever moved — a user's own numbers must stay in effect across the update. With the key,
// the key decides. AUTO never writes a resolved number over a stored one, so an older build reads its own numbers back.
TEST_CASE("CC settings: STAR TUNING takes over an old INI only when its five numbers were never moved") {
    for (const wchar_t* prefix : { L"SDR_", L"HDR_" }) {
        const std::wstring p(prefix);
        struct Key { const wchar_t* key; const wchar_t* value; bool wantAuto; };
        // the five governed keys as an older build saved them (%.4f floats), then one of them moved at a time
        const Key oldDefaults[] = { { L"FaldStarKeepNits", L"100.0000", true }, { L"FaldStarEvenReach", L"8", true },
                                    { L"FaldStarAreaLo", L"40.0000", true }, { L"FaldStarAreaHi", L"160.0000", true },
                                    { L"FaldStarReach", L"2", true } };
        const Key cases[] = {
            { nullptr, nullptr, true },                                 // all five at the old defaults
            { L"FaldStarKeepNits", L"120.0000", false },
            { L"FaldStarEvenReach", L"4", false },
            { L"FaldStarAreaHi", L"200.0000", false },
            { L"FaldStarAreaLo", L"30.0000", false },
            { L"FaldStarReach", L"3", false },
            { L"FaldStarEven", L"0.5000", true },                       // not a number AUTO governs
            { L"FaldStarStrength", L"0.5000", true },
            { L"FaldStarTargetSigma", L"1.0000", true },
        };
        for (const Key& c : cases) {
            CAPTURE(c.key ? Narrow(c.key) : std::string("old defaults"));
            TempIni ini;
            auto put = [&](const wchar_t* k, const wchar_t* v) { WritePrivateProfileStringW(L"TestMon", (p + k).c_str(), v, ini.c_str()); };
            put(L"FaldStarfield", L"true");
            for (const Key& k : oldDefaults) put(k.key, k.value);
            if (c.key) put(c.key, c.value);
            ColorCorrectionSettings loaded;
            LoadColorCorrectionSettings(L"TestMon", prefix, loaded, ini.c_str());
            CHECK(loaded.fald.star.autoTune == c.wantAuto);
            // the answer is written down: what the next load finds no longer depends on the numbers
            SaveColorCorrectionSettings(L"TestMon", prefix, loaded, ini.c_str());
            wchar_t key[8] = {};
            GetPrivateProfileStringW(L"TestMon", (p + L"FaldStarAuto").c_str(), L"", key, 8, ini.c_str());
            CHECK(std::wstring(key) == (c.wantAuto ? L"1" : L"0"));
            ColorCorrectionSettings again;
            LoadColorCorrectionSettings(L"TestMon", prefix, again, ini.c_str());
            CHECK(again.fald.star.autoTune == c.wantAuto);
        }
        // a partial old file: absent numbers are the defaults
        {
            TempIni ini;
            WritePrivateProfileStringW(L"TestMon", (p + L"FaldStarfield").c_str(), L"true", ini.c_str());
            ColorCorrectionSettings loaded;
            LoadColorCorrectionSettings(L"TestMon", prefix, loaded, ini.c_str());
            CHECK(loaded.fald.star.autoTune);
        }
    }
}

TEST_CASE("CC settings: an explicit FaldStarAuto decides, and AUTO leaves the stored numbers alone") {
    for (const wchar_t* prefix : { L"SDR_", L"HDR_" }) {
        const std::wstring p(prefix);
        TempIni ini;
        auto put = [&](const wchar_t* k, const wchar_t* v) { WritePrivateProfileStringW(L"TestMon", (p + k).c_str(), v, ini.c_str()); };
        auto get = [&](const wchar_t* k) {
            wchar_t v[32] = {};
            GetPrivateProfileStringW(L"TestMon", (p + k).c_str(), L"", v, 32, ini.c_str());
            return std::wstring(v);
        };
        // CUSTOM at the old defaults stays CUSTOM, over a save and a load
        put(L"FaldStarAuto", L"0");
        for (int round = 0; round < 2; round++) {
            ColorCorrectionSettings cc;
            LoadColorCorrectionSettings(L"TestMon", prefix, cc, ini.c_str());
            CHECK_FALSE(cc.fald.star.autoTune);
            CHECK(FaldStarIsV1Defaults(cc.fald.star.keepNits, cc.fald.star.evenReach, cc.fald.star.areaLo,
                                       cc.fald.star.areaHi, cc.fald.star.reach));
            SaveColorCorrectionSettings(L"TestMon", prefix, cc, ini.c_str());
            CHECK(get(L"FaldStarAuto") == L"0");
        }
        // AUTO over the user's own numbers: AUTO is in effect, the numbers are still there after a save
        put(L"FaldStarAuto", L"1");
        put(L"FaldStarKeepNits", L"120");
        put(L"FaldStarEvenReach", L"4");
        put(L"FaldStarAreaLo", L"30");
        put(L"FaldStarAreaHi", L"200");
        put(L"FaldStarReach", L"3");
        for (int round = 0; round < 2; round++) {
            ColorCorrectionSettings cc;
            LoadColorCorrectionSettings(L"TestMon", prefix, cc, ini.c_str());
            CHECK(cc.fald.star.autoTune);
            CHECK(cc.fald.star.keepNits == 120.0f);
            CHECK(cc.fald.star.evenReach == 4u);
            CHECK(cc.fald.star.areaLo == 30.0f);
            CHECK(cc.fald.star.areaHi == 200.0f);
            CHECK(cc.fald.star.reach == 3u);
            SaveColorCorrectionSettings(L"TestMon", prefix, cc, ini.c_str());
            CHECK(get(L"FaldStarAuto") == L"1");
            CHECK(std::stof(get(L"FaldStarKeepNits")) == 120.0f);
            CHECK(get(L"FaldStarEvenReach") == L"4");
            CHECK(std::stof(get(L"FaldStarAreaLo")) == 30.0f);
            CHECK(std::stof(get(L"FaldStarAreaHi")) == 200.0f);
            CHECK(get(L"FaldStarReach") == L"3");
        }
        // hand-edited: the words every other switch takes work here too; garbage reads as an absent key
        put(L"FaldStarAuto", L"false");
        ColorCorrectionSettings off;
        LoadColorCorrectionSettings(L"TestMon", prefix, off, ini.c_str());
        CHECK_FALSE(off.fald.star.autoTune);
        put(L"FaldStarAuto", L"true");
        ColorCorrectionSettings on;
        LoadColorCorrectionSettings(L"TestMon", prefix, on, ini.c_str());
        CHECK(on.fald.star.autoTune);
        put(L"FaldStarAuto", L"maybe");
        ColorCorrectionSettings garbage;
        LoadColorCorrectionSettings(L"TestMon", prefix, garbage, ini.c_str());
        CHECK_FALSE(garbage.fald.star.autoTune);                        // the numbers were moved: CUSTOM
    }
    // per mode: one mode's switch never moves the other's
    TempIni ini;
    ColorCorrectionSettings sdr, hdr;
    sdr.fald.star.autoTune = false;
    SaveColorCorrectionSettings(L"TestMon", L"SDR_", sdr, ini.c_str());
    SaveColorCorrectionSettings(L"TestMon", L"HDR_", hdr, ini.c_str());
    ColorCorrectionSettings a, b;
    LoadColorCorrectionSettings(L"TestMon", L"SDR_", a, ini.c_str());
    LoadColorCorrectionSettings(L"TestMon", L"HDR_", b, ini.c_str());
    CHECK_FALSE(a.fald.star.autoTune);
    CHECK(b.fald.star.autoTune);
}

// An INI written before the 2026-11-12 FALD removals: the flank fade (<mode>_FaldFlankFade, its reserved item L
// <mode>_FaldLowExt, [General] FaldFlankFadeForce), LED lag's first-order modes 1 / 2 (<mode>_FaldTemporalMode 1 / 2 with
// <mode>_FaldTauRiseMs / FallMs / DelayFrames) and the core's A/B key (<mode>_FaldCoreModeTest). It must load cleanly —
// the fade on in the file included: nothing left can run it, so the picture is the fade-off one —, a removed LED-lag mode
// loads as OFF (not as the panel clock: that is a different, panel-specific law the user never chose), the core is KC5
// whatever the key says, and the next save deletes every dead key.
TEST_CASE("CC settings: an INI from before the FALD removals loads cleanly and loses the dead keys on the next save") {
    const struct { const wchar_t* mode; unsigned int want; } modes[] = { { L"0", 0u }, { L"1", 0u }, { L"2", 0u }, { L"3", FALD_TEMPORAL_PANEL } };
    for (const auto& md : modes) {
        for (const wchar_t* prefix : { L"SDR_", L"HDR_" }) {
            TempIni ini;
            const std::wstring p(prefix);
            auto put = [&](const wchar_t* k, const wchar_t* v) { WritePrivateProfileStringW(L"TestMon", (p + k).c_str(), v, ini.c_str()); };
            put(L"FaldEnabled", L"true");
            put(L"FaldParamsPath", L"C:\\panels\\pa32.bin");
            put(L"FaldTemporalMode", md.mode);
            put(L"FaldTauRiseMs", L"100.0000");
            put(L"FaldTauFallMs", L"100.0000");
            put(L"FaldDelayFrames", L"2");
            put(L"FaldTemporalClosure", L"0.7200");
            put(L"FaldTemporalParity", L"-1");
            put(L"FaldFlankFade", L"true");
            put(L"FaldLowExt", L"true");
            put(L"FaldCoreModeTest", L"0");
            WritePrivateProfileStringW(L"General", L"FaldFlankFadeForce", L"true", ini.c_str());

            ColorCorrectionSettings loaded;
            LoadColorCorrectionSettings(L"TestMon", prefix, loaded, ini.c_str());
            CHECK(loaded.fald.enabled);
            CHECK(loaded.fald.paramsPath == L"C:\\panels\\pa32.bin");
            CHECK(loaded.fald.temporalMode == md.want);
            CHECK(loaded.fald.clockClosure == doctest::Approx(0.72f).epsilon(1e-4));
            CHECK(loaded.fald.clockParity == -1);
            CHECK(loaded.fald.coreMode == FALD_CORE_MODE_KC5);   // FaldCoreModeTest=0 (C) is no longer read

            SaveColorCorrectionSettings(L"TestMon", prefix, loaded, ini.c_str());
            wchar_t buf[64] = {};
            for (const wchar_t* k : { L"FaldTauRiseMs", L"FaldTauFallMs", L"FaldDelayFrames", L"FaldFlankFade", L"FaldLowExt",
                                      L"FaldCoreModeTest" }) {
                const DWORD n = GetPrivateProfileStringW(L"TestMon", (p + k).c_str(), L"<absent>", buf, 64, ini.c_str());
                CHECK_MESSAGE(std::wstring(buf, n) == L"<absent>", "the dead key survived a save");
            }
            GetPrivateProfileStringW(L"TestMon", (p + L"FaldTemporalMode").c_str(), L"", buf, 64, ini.c_str());
            CHECK(std::wstring(buf) == std::to_wstring(md.want));   // a removed mode is saved as off
            ColorCorrectionSettings again;                          // and the saved file loads the same
            LoadColorCorrectionSettings(L"TestMon", prefix, again, ini.c_str());
            CHECK(again.fald.temporalMode == md.want);
            CHECK(again.fald.enabled);
        }
    }
}
TEST_CASE("CC settings: 24Gamma not persisted (moved to MHC)") {
    TempIni ini;
    ColorCorrectionSettings original;
    original.grayscale.use24Gamma = true;  // moved to MHC — should NOT persist

    SaveColorCorrectionSettings(L"TestMon", L"SDR_", original, ini.c_str());

    ColorCorrectionSettings loaded;
    LoadColorCorrectionSettings(L"TestMon", L"SDR_", loaded, ini.c_str());

    CHECK(loaded.grayscale.use24Gamma == false);
}

// ============================================================================
// MHC Settings Round-Trip
// ============================================================================

TEST_CASE("MHC settings: default round-trip") {
    TempIni ini;
    MHCSettings original;
    original.baseGrayscale.pointCount = 20;
    original.baseGrayscale.initLinear();

    SaveMHCSettings(L"TestMon", L"SDR_", original, ini.c_str());

    MHCSettings loaded;
    LoadMHCSettings(L"TestMon", L"SDR_", loaded, ini.c_str());

    CHECK(loaded.enabled == original.enabled);
    CHECK(loaded.primariesEnabled == original.primariesEnabled);
}

TEST_CASE("MHC settings: with profile path") {
    TempIni ini;
    MHCSettings original;
    original.enabled = true;
    original.profilePath = L"C:\\test\\profile.icm";
    original.baseGrayscale.pointCount = 20;
    original.baseGrayscale.initLinear();

    SaveMHCSettings(L"TestMon", L"SDR_", original, ini.c_str());

    MHCSettings loaded;
    LoadMHCSettings(L"TestMon", L"SDR_", loaded, ini.c_str());

    CHECK(loaded.enabled == true);
    CHECK(loaded.profilePath == L"C:\\test\\profile.icm");
}

TEST_CASE("MHC settings: with source file") {
    TempIni ini;
    MHCSettings original;
    original.sourceFilePath = L"D:\\calibration\\test.cube";
    original.sourceIs1DCube = true;
    original.baseGrayscale.pointCount = 20;
    original.baseGrayscale.initLinear();

    SaveMHCSettings(L"TestMon", L"SDR_", original, ini.c_str());

    MHCSettings loaded;
    LoadMHCSettings(L"TestMon", L"SDR_", loaded, ini.c_str());

    CHECK(loaded.sourceFilePath == L"D:\\calibration\\test.cube");
    CHECK(loaded.sourceIs1DCube == true);
}

TEST_CASE("MHC settings: with metadata") {
    TempIni ini;
    MHCSettings original;
    original.metaPrimaries = L"P3-D65";
    original.metaGamma = L"2.2";
    original.metaPeakNits = 1000.0f;
    original.baseGrayscale.pointCount = 20;
    original.baseGrayscale.initLinear();

    SaveMHCSettings(L"TestMon", L"HDR_", original, ini.c_str());

    MHCSettings loaded;
    LoadMHCSettings(L"TestMon", L"HDR_", loaded, ini.c_str());

    CHECK(loaded.metaPrimaries == L"P3-D65");
    CHECK(loaded.metaGamma == L"2.2");
    CHECK(loaded.metaPeakNits == doctest::Approx(1000.0f).epsilon(0.001));
}

TEST_CASE("MHC settings: with primaries") {
    TempIni ini;
    MHCSettings original;
    original.primariesEnabled = true;
    original.customPrimaries = {0.6800f, 0.3200f, 0.2650f, 0.6900f, 0.1500f, 0.0600f, 0.3127f, 0.3290f, L"Custom"};
    original.baseGrayscale.pointCount = 20;
    original.baseGrayscale.initLinear();

    SaveMHCSettings(L"TestMon", L"SDR_", original, ini.c_str());

    MHCSettings loaded;
    LoadMHCSettings(L"TestMon", L"SDR_", loaded, ini.c_str());

    CHECK(loaded.primariesEnabled == true);
    CHECK(loaded.customPrimaries.Rx == doctest::Approx(0.6800f).epsilon(0.0001));
    CHECK(loaded.customPrimaries.Gy == doctest::Approx(0.6900f).epsilon(0.0001));
}

// ============================================================================
// Bool Edge Cases
// ============================================================================

TEST_CASE("Bool: unrecognized value returns default") {
    TempIni ini;
    WritePrivateProfileStringW(L"Test", L"maybe", L"maybe", ini.c_str());
    WritePrivateProfileStringW(L"Test", L"two", L"2", ini.c_str());
    WritePrivateProfileStringW(L"Test", L"on", L"on", ini.c_str());

    CHECK(GetPrivateProfileBool(L"Test", L"maybe", false, ini.c_str()) == false);
    CHECK(GetPrivateProfileBool(L"Test", L"maybe", true, ini.c_str()) == true);
    CHECK(GetPrivateProfileBool(L"Test", L"two", false, ini.c_str()) == false);
    CHECK(GetPrivateProfileBool(L"Test", L"on", false, ini.c_str()) == false);
}

// ============================================================================
// Float I/O Locale Safety
// ============================================================================

TEST_CASE("Float: round-trip preserves decimal point") {
    TempIni ini;
    // Values that would break under comma-decimal locales (e.g. 0.6400 → "0,6400")
    float testValues[] = { 0.6400f, 0.3300f, 0.0001f, 1.0f, 0.0f, -0.5f, 999.123f };
    for (int i = 0; i < 7; i++) {
        wchar_t key[32];
        swprintf(key, 32, L"val%d", i);
        WritePrivateProfileFloat(L"FloatTest", key, testValues[i], ini.c_str());
    }
    for (int i = 0; i < 7; i++) {
        wchar_t key[32];
        swprintf(key, 32, L"val%d", i);
        float loaded = GetPrivateProfileFloat(L"FloatTest", key, -999.0f, ini.c_str());
        CHECK(loaded == doctest::Approx(testValues[i]).epsilon(0.0001));
    }
}

TEST_CASE("Float: default returned for missing key") {
    TempIni ini;
    float result = GetPrivateProfileFloat(L"NonExistent", L"missing", 42.0f, ini.c_str());
    CHECK(result == doctest::Approx(42.0f).epsilon(0.001));
}

TEST_CASE("Float: a value that is not entirely a finite number returns the default") {
    // A hand-edited "abc" used to parse as 0 and then be clamped into range and applied
    // (MaxTmlPeak=abc -> a 10-nit display peak override).
    TempIni ini;
    const wchar_t* bad[] = { L"abc", L"12abc", L"inf", L"-inf", L"nan", L"1e400", L"--5", L"." };
    for (const wchar_t* v : bad) {
        WritePrivateProfileStringW(L"F", L"k", v, ini.c_str());
        CHECK(GetPrivateProfileFloat(L"F", L"k", 42.0f, ini.c_str()) == 42.0f);
    }
    WritePrivateProfileStringW(L"F", L"k", L"1000\t ", ini.c_str());   // trailing whitespace is fine
    CHECK(GetPrivateProfileFloat(L"F", L"k", 42.0f, ini.c_str()) == 1000.0f);
    WritePrivateProfileStringW(L"F", L"k", L"-0.25", ini.c_str());
    CHECK(GetPrivateProfileFloat(L"F", L"k", 42.0f, ini.c_str()) == -0.25f);
    WritePrivateProfileStringW(L"F", L"k", L"1e3", ini.c_str());
    CHECK(GetPrivateProfileFloat(L"F", L"k", 42.0f, ini.c_str()) == 1000.0f);
}

TEST_CASE("Monitor settings: the Windows tone map replaces the pre-3.0 MaxTML override") {
    TempIni ini;
    auto load = [&](const wchar_t* section) {
        MonitorSettings ms;
        LoadMonitorSettings(section, ms, ini.c_str());
        return ms.windowsToneMap;
    };
    // Nothing written: Auto (10000 nits exactly while DesktopLUT tone maps).
    CHECK(load(L"Fresh") == WindowsToneMap::Auto);
    // The override on at 10000 with DesktopLUT's tone map on: Auto is the same while it runs.
    WritePrivateProfileStringW(L"A", L"MaxTmlEnabled", L"true", ini.c_str());
    WritePrivateProfileStringW(L"A", L"MaxTmlPeak", L"10000.0000", ini.c_str());
    WritePrivateProfileStringW(L"A", L"HDR_TonemapEnabled", L"true", ini.c_str());
    CHECK(load(L"A") == WindowsToneMap::Auto);
    // ...with the tone map off, the user tone maps elsewhere and wanted Windows out regardless: Bypass.
    WritePrivateProfileStringW(L"A", L"HDR_TonemapEnabled", L"false", ini.c_str());
    CHECK(load(L"A") == WindowsToneMap::Bypass);
    // A custom peak, the override off, or a value that is not a number: Auto.
    WritePrivateProfileStringW(L"A", L"MaxTmlPeak", L"1000.0000", ini.c_str());
    CHECK(load(L"A") == WindowsToneMap::Auto);
    WritePrivateProfileStringW(L"A", L"MaxTmlPeak", L"abc", ini.c_str());
    CHECK(load(L"A") == WindowsToneMap::Auto);
    WritePrivateProfileStringW(L"A", L"MaxTmlPeak", L"10000", ini.c_str());
    WritePrivateProfileStringW(L"A", L"MaxTmlEnabled", L"false", ini.c_str());
    CHECK(load(L"A") == WindowsToneMap::Auto);
    // The new key wins over the old ones, and a save writes it and drops them.
    WritePrivateProfileStringW(L"A", L"MaxTmlEnabled", L"true", ini.c_str());
    WritePrivateProfileStringW(L"A", L"WindowsToneMap", L"panel", ini.c_str());
    CHECK(load(L"A") == WindowsToneMap::Panel);
    MonitorSettings ms;
    LoadMonitorSettings(L"A", ms, ini.c_str());
    SaveMonitorSettings(L"A", ms, ini.c_str());
    wchar_t buf[32] = {};
    GetPrivateProfileStringW(L"A", L"WindowsToneMap", L"", buf, 32, ini.c_str());
    CHECK(std::wstring(buf) == L"panel");
    GetPrivateProfileStringW(L"A", L"MaxTmlEnabled", L"<absent>", buf, 32, ini.c_str());
    CHECK(std::wstring(buf) == L"<absent>");
    GetPrivateProfileStringW(L"A", L"MaxTmlPeak", L"<absent>", buf, 32, ini.c_str());
    CHECK(std::wstring(buf) == L"<absent>");
    // Any spelling it does not know is Auto; the keys are case-insensitive.
    WritePrivateProfileStringW(L"A", L"WindowsToneMap", L"BYPASS", ini.c_str());
    CHECK(load(L"A") == WindowsToneMap::Bypass);
    WritePrivateProfileStringW(L"A", L"WindowsToneMap", L"sometimes", ini.c_str());
    CHECK(load(L"A") == WindowsToneMap::Auto);
}

// ============================================================================
// Tonemap Case-Insensitive Parsing
// ============================================================================

TEST_CASE("Tonemap: string to enum case-insensitive") {
    CHECK(StringToTonemapCurve(L"bt2390") == TonemapCurve::BT2390);
    CHECK(StringToTonemapCurve(L"softclip") == TonemapCurve::SoftClip);
    CHECK(StringToTonemapCurve(L"reinhard") == TonemapCurve::Reinhard);
    CHECK(StringToTonemapCurve(L"bt2446a") == TonemapCurve::BT2446A);
    CHECK(StringToTonemapCurve(L"hardclip") == TonemapCurve::HardClip);
}

// ============================================================================
// C Locale (locale-independent parsing)
// ============================================================================

TEST_CASE("GetCLocale: returns valid locale handle") {
    _locale_t loc = GetCLocale();
    CHECK(loc != nullptr);
    CHECK(GetCLocale() == loc);  // Same cached handle
}

TEST_CASE("GetCLocale: float parsing with C locale") {
    _locale_t loc = GetCLocale();
    wchar_t* end = nullptr;
    double result = _wcstod_l(L"0.6400", &end, loc);
    CHECK(result == doctest::Approx(0.64).epsilon(0.0001));
    CHECK(*end == L'\0');
}

TEST_CASE("GetCLocale: handles negative and zero values") {
    _locale_t loc = GetCLocale();
    wchar_t* end = nullptr;
    CHECK(_wcstod_l(L"0.0", &end, loc) == doctest::Approx(0.0).epsilon(0.0001));
    CHECK(_wcstod_l(L"-0.5", &end, loc) == doctest::Approx(-0.5).epsilon(0.0001));
    CHECK(_wcstod_l(L"999.123", &end, loc) == doctest::Approx(999.123).epsilon(0.001));
}

// ============================================================================
// Float Written Format
// ============================================================================

TEST_CASE("Float: written value uses decimal point (not comma)") {
    TempIni ini;
    WritePrivateProfileFloat(L"Test", L"val", 0.6400f, ini.c_str());
    wchar_t buf[64] = {};
    GetPrivateProfileStringW(L"Test", L"val", L"", buf, 64, ini.c_str());
    std::wstring raw(buf);
    CHECK(raw.find(L'.') != std::wstring::npos);
    CHECK(raw.find(L',') == std::wstring::npos);
}

// ============================================================================
// HDR CC Persistence
// ============================================================================

TEST_CASE("CC settings: HDR primaries/grayscale not persisted") {
    TempIni ini;
    ColorCorrectionSettings original;
    original.primariesEnabled = true;
    original.grayscale.enabled = true;
    original.grayscale.pointCount = 20;
    original.grayscale.initLinearPQ();
    original.tonemap.enabled = true;
    original.tonemap.curve = TonemapCurve::BT2390;

    SaveColorCorrectionSettings(L"TestMon", L"HDR_", original, ini.c_str());

    ColorCorrectionSettings loaded;
    LoadColorCorrectionSettings(L"TestMon", L"HDR_", loaded, ini.c_str());

    CHECK(loaded.tonemap.enabled == true);
    CHECK(loaded.tonemap.curve == TonemapCurve::BT2390);
    CHECK(loaded.primariesEnabled == false);
    CHECK(loaded.grayscale.enabled == false);
}

// ============================================================================
// MHC Settings Extended Round-Trips
// ============================================================================

TEST_CASE("MHC settings: grayscale points round-trip") {
    TempIni ini;
    MHCSettings original;
    original.enabled = true;
    original.baseGrayscale.pointCount = 20;
    original.baseGrayscale.initLinear();
    original.baseGrayscale.points[5] = 0.123f;
    original.baseGrayscale.points[10] = 0.456f;
    original.baseGrayscale.enabled = true;

    SaveMHCSettings(L"TestMon", L"SDR_", original, ini.c_str());

    MHCSettings loaded;
    LoadMHCSettings(L"TestMon", L"SDR_", loaded, ini.c_str());

    CHECK(loaded.baseGrayscale.enabled == true);
    CHECK(loaded.baseGrayscale.pointCount == 20);
    CHECK(loaded.baseGrayscale.points[5] == doctest::Approx(0.123f).epsilon(0.001));
    CHECK(loaded.baseGrayscale.points[10] == doctest::Approx(0.456f).epsilon(0.001));
}

TEST_CASE("MHC settings: white balance round-trip") {
    TempIni ini;
    MHCSettings original;
    original.baseGrayscale.pointCount = 20;
    original.baseGrayscale.initLinear();
    original.whiteBalanceEnabled = true;
    original.whiteBalanceWx = 0.3100f;
    original.whiteBalanceWy = 0.3200f;

    SaveMHCSettings(L"TestMon", L"SDR_", original, ini.c_str());

    MHCSettings loaded;
    LoadMHCSettings(L"TestMon", L"SDR_", loaded, ini.c_str());

    CHECK(loaded.whiteBalanceEnabled == true);
    CHECK(loaded.whiteBalanceWx == doctest::Approx(0.3100f).epsilon(0.0001));
    CHECK(loaded.whiteBalanceWy == doctest::Approx(0.3200f).epsilon(0.0001));
}

// ============================================================================
// Per-channel RGB Deviations
// ============================================================================

TEST_CASE("CC settings: grayscale deviations not persisted (moved to MHC)") {
    TempIni ini;
    ColorCorrectionSettings original;
    original.grayscale.enabled = true;
    original.grayscale.pointCount = 20;
    original.grayscale.initLinear();
    original.grayscale.rgbDeviations[0][5] = 0.95f;

    SaveColorCorrectionSettings(L"TestMon", L"SDR_", original, ini.c_str());

    ColorCorrectionSettings loaded;
    LoadColorCorrectionSettings(L"TestMon", L"SDR_", loaded, ini.c_str());

    // Grayscale moved to MHC — deviations should be empty (not loaded)
    CHECK(loaded.grayscale.enabled == false);
    CHECK(loaded.grayscale.rgbDeviations[0].empty());
}

// ============================================================================
// Per-display sections: identity-keyed [Display<slot>] + legacy [Monitor<N>]
// ============================================================================

TEST_CASE("Sections: none saved yields an empty index list") {
    TempIni ini;
    WritePrivateProfileStringW(L"General", L"StartMinimized", L"true", ini.c_str());
    CHECK(EnumerateSavedSectionIndices(kDisplaySectionPrefix, ini.c_str()).empty());
    CHECK(EnumerateSavedSectionIndices(kLegacySectionPrefix, ini.c_str()).empty());
}

TEST_CASE("Sections: indices come back sorted, unique, per prefix") {
    TempIni ini;
    WritePrivateProfileStringW(L"General", L"StartMinimized", L"true", ini.c_str());
    WritePrivateProfileStringW(L"Monitor1", L"LUT_SDR", L"", ini.c_str());
    WritePrivateProfileStringW(L"Monitor0", L"LUT_SDR", L"", ini.c_str());
    WritePrivateProfileStringW(L"Display3", L"LUT_SDR", L"", ini.c_str());
    WritePrivateProfileStringW(L"Display0", L"LUT_SDR", L"", ini.c_str());

    auto legacy = EnumerateSavedSectionIndices(kLegacySectionPrefix, ini.c_str());
    REQUIRE(legacy.size() == 2);
    CHECK(legacy[0] == 0);
    CHECK(legacy[1] == 1);

    auto display = EnumerateSavedSectionIndices(kDisplaySectionPrefix, ini.c_str());
    REQUIRE(display.size() == 2);
    CHECK(display[0] == 0);
    CHECK(display[1] == 3);
}

TEST_CASE("Sections: only exact <prefix><digits> names count") {
    TempIni ini;
    WritePrivateProfileStringW(L"Monitor0", L"LUT_SDR", L"", ini.c_str());
    WritePrivateProfileStringW(L"Monitors", L"LUT_SDR", L"", ini.c_str());
    WritePrivateProfileStringW(L"MonitorX", L"LUT_SDR", L"", ini.c_str());
    WritePrivateProfileStringW(L"Monitor 7", L"LUT_SDR", L"", ini.c_str());
    WritePrivateProfileStringW(L"Monitor-1", L"LUT_SDR", L"", ini.c_str());
    WritePrivateProfileStringW(L"Monitor2b", L"LUT_SDR", L"", ini.c_str());
    WritePrivateProfileStringW(L"Monitor006", L"LUT_SDR", L"", ini.c_str());  // not the canonical "Monitor6"
    WritePrivateProfileStringW(L"Display1", L"LUT_SDR", L"", ini.c_str());  // other prefix
    auto legacy = EnumerateSavedSectionIndices(kLegacySectionPrefix, ini.c_str());
    REQUIRE(legacy.size() == 1);
    CHECK(legacy[0] == 0);
}

TEST_CASE("Sections: the prefix is matched case-insensitively, like the profile API") {
    // "[display3]" receives every write addressed to "Display3" (the API is case-insensitive),
    // so it must also be listed — and read back — as slot 3.
    TempIni ini;
    WritePrivateProfileStringW(L"display3", L"LUT_SDR", L"C:\\luts\\lower.cube", ini.c_str());
    WritePrivateProfileStringW(L"monitor5", L"LUT_SDR", L"", ini.c_str());
    auto display = EnumerateSavedSectionIndices(kDisplaySectionPrefix, ini.c_str());
    REQUIRE(display.size() == 1);
    CHECK(display[0] == 3);
    auto legacy = EnumerateSavedSectionIndices(kLegacySectionPrefix, ini.c_str());
    REQUIRE(legacy.size() == 1);
    CHECK(legacy[0] == 5);
    MonitorSettings ms;
    LoadMonitorSettings(L"Display3", ms, ini.c_str());
    CHECK(ms.sdrPath == L"C:\\luts\\lower.cube");
}

TEST_CASE("Sections: out-of-range index is ignored, not clamped") {
    TempIni ini;
    WritePrivateProfileStringW(L"Display1", L"LUT_SDR", L"", ini.c_str());
    WritePrivateProfileStringW(L"Display99999", L"LUT_SDR", L"", ini.c_str());
    auto display = EnumerateSavedSectionIndices(kDisplaySectionPrefix, ini.c_str());
    REQUIRE(display.size() == 1);
    CHECK(display[0] == 1);
}

TEST_CASE("Monitor settings: section round-trip keeps LUTs, the Windows tone map, DG/WB/MHC") {
    TempIni ini;
    MonitorSettings original;
    original.hdrPath = L"C:\\luts\\mon1_hdr.cube";
    original.windowsToneMap = WindowsToneMap::Panel;
    original.hdrMHC.enabled = true;
    original.hdrMHC.profilePath = L"C:\\WINDOWS\\system32\\spool\\drivers\\color\\DesktopLUT_Mon1_HDR_1.icm";
    original.hdrMHC.desktopGammaEnabled = true;
    original.hdrMHC.whiteBalanceEnabled = true;
    original.hdrMHC.whiteBalanceWx = 0.3100f;
    original.hdrMHC.whiteBalanceWy = 0.3200f;
    original.hdrMHC.activePerm = MHCSettings::PERM_WB | MHCSettings::PERM_DG;
    original.hdrMHC.permPaths[original.hdrMHC.activePerm] = original.hdrMHC.profilePath;
    original.hdrMHC.baseGrayscale.pointCount = 20;
    original.hdrMHC.baseGrayscale.initLinear();
    original.sdrMHC.baseGrayscale.pointCount = 20;
    original.sdrMHC.baseGrayscale.initLinear();

    SaveMonitorSettings(L"Display7", original, ini.c_str());

    MonitorSettings ms;
    LoadMonitorSettings(L"Display7", ms, ini.c_str());
    CHECK(ms.sdrPath.empty());
    CHECK(ms.hdrPath == L"C:\\luts\\mon1_hdr.cube");
    CHECK(ms.windowsToneMap == WindowsToneMap::Panel);
    CHECK(ms.hdrMHC.enabled == true);
    CHECK(ms.hdrMHC.profileName == L"DesktopLUT_Mon1_HDR_1.icm");
    CHECK(ms.hdrMHC.desktopGammaEnabled == true);
    CHECK(ms.hdrMHC.whiteBalanceEnabled == true);
    CHECK(ms.hdrMHC.whiteBalanceWx == doctest::Approx(0.3100f).epsilon(0.001));
    CHECK(ms.hdrMHC.whiteBalanceWy == doctest::Approx(0.3200f).epsilon(0.001));
    CHECK(ms.hdrMHC.activePerm == (MHCSettings::PERM_WB | MHCSettings::PERM_DG));
    CHECK(ms.hdrMHC.permNames[ms.hdrMHC.activePerm] == L"DesktopLUT_Mon1_HDR_1.icm");
    CHECK(ms.sdrMHC.enabled == false);
    // No stage switch used: the bypass flags are off and the bypass variant slots (8..31) wrote nothing.
    CHECK_FALSE(ms.hdrLutBypass);
    CHECK_FALSE(ms.hdrMHC.bypassPrimaries);
    CHECK_FALSE(ms.hdrMHC.bypassGrayscale);
    wchar_t probe[64] = {};
    GetPrivateProfileStringW(L"Display7", L"HDR_MHCPermPath9", L"<absent>", probe, 64, ini.c_str());
    CHECK(std::wstring(probe) == L"<absent>");
    GetPrivateProfileStringW(L"Display7", L"HDR_MHCPermPath7", L"<absent>", probe, 64, ini.c_str());
    CHECK(std::wstring(probe) == L"");   // the classic eight are written as before
    // Bookkeeping is not part of the per-monitor keys.
    CHECK(ms.slot == -1);
    CHECK(ms.legacyIndex == -1);
    CHECK(ms.identity.empty());

    // A section that does not exist is a clean default, not a partial copy of a neighbor.
    MonitorSettings none;
    LoadMonitorSettings(L"Display8", none, ini.c_str());
    CHECK(none.hdrPath.empty());
    CHECK(none.hdrMHC.enabled == false);
    CHECK(none.hdrMHC.desktopGammaEnabled == false);
}

TEST_CASE("Monitor settings: stage bypasses and their profile variants round-trip") {
    TempIni ini;
    MonitorSettings original;
    original.hdrPath = L"C:\\luts\\hdr.cube";
    original.hdrLutBypass = true;
    original.hdrMHC.enabled = true;
    original.hdrMHC.bypassGrayscale = true;
    original.sdrMHC.bypassPrimaries = true;
    const uint8_t perm = MHCSettings::PERM_WB | MHCSettings::PERM_NOGRAY;
    original.hdrMHC.activePerm = perm;
    original.hdrMHC.permPaths[perm] = L"C:\\color\\DesktopLUT_Mon0_HDR_P17_1.icm";
    original.hdrMHC.permDgWhiteNits[perm] = 0.0f;
    original.hdrMHC.baseGrayscale.pointCount = 20;
    original.hdrMHC.baseGrayscale.initLinear();
    original.sdrMHC.baseGrayscale.pointCount = 20;
    original.sdrMHC.baseGrayscale.initLinear();
    SaveMonitorSettings(L"Display2", original, ini.c_str());

    MonitorSettings ms;
    LoadMonitorSettings(L"Display2", ms, ini.c_str());
    CHECK(ms.hdrLutBypass);
    CHECK_FALSE(ms.sdrLutBypass);
    CHECK(ms.hdrMHC.bypassGrayscale);
    CHECK_FALSE(ms.hdrMHC.bypassPrimaries);
    CHECK(ms.sdrMHC.bypassPrimaries);
    CHECK(ms.hdrMHC.activePerm == perm);
    CHECK(ms.hdrMHC.permNames[perm] == L"DesktopLUT_Mon0_HDR_P17_1.icm");
    CHECK(ms.hdrMHC.permDgWhiteNits[perm] == 0.0f);
    // The cube that runs: none while bypassed, the configured one otherwise.
    CHECK(LiveLutPath(ms, true).empty());
    ms.hdrLutBypass = false;
    CHECK(LiveLutPath(ms, true) == L"C:\\luts\\hdr.cube");
}

TEST_CASE("Pool: loads identity-keyed displays and unclaimed legacy sections") {
    TempIni ini;
    WritePrivateProfileStringW(L"Display3", L"DevicePath", L"\\\\?\\DISPLAY#GSM84CD#5&14ca04b&2&UID4352#{guid}", ini.c_str());
    WritePrivateProfileStringW(L"Display3", L"EdidId", L"GSM84CD-16843009", ini.c_str());
    WritePrivateProfileStringW(L"Display3", L"DisplayName", L"LG TV SSCR2", ini.c_str());
    WritePrivateProfileStringW(L"Display3", L"Label", L"Living room TV", ini.c_str());
    WritePrivateProfileStringW(L"Display3", L"LUT_SDR", L"C:\\luts\\lg.cube", ini.c_str());
    WritePrivateProfileStringW(L"Monitor0", L"LUT_SDR", L"C:\\luts\\mon0.cube", ini.c_str());
    WritePrivateProfileStringW(L"Monitor1", L"LUT_SDR", L"C:\\luts\\mon1.cube", ini.c_str());

    std::vector<MonitorSettings> pool;
    LoadMonitorSettingsPool(pool, ini.c_str());
    REQUIRE(pool.size() == 3);

    CHECK(pool[0].slot == 3);
    CHECK(pool[0].legacyIndex == -1);
    CHECK(pool[0].identity.devicePath == L"\\\\?\\DISPLAY#GSM84CD#5&14ca04b&2&UID4352#{guid}");
    CHECK(pool[0].identity.edidId == L"GSM84CD-16843009");
    CHECK(pool[0].identity.friendlyName == L"LG TV SSCR2");
    CHECK(pool[0].label == L"Living room TV");   // the user's name rides with the display
    CHECK(pool[0].sdrPath == L"C:\\luts\\lg.cube");

    CHECK(pool[1].slot == -1);
    CHECK(pool[1].label.empty());
    CHECK(pool[1].legacyIndex == 0);
    CHECK(pool[1].identity.empty());
    CHECK(pool[1].sdrPath == L"C:\\luts\\mon0.cube");

    CHECK(pool[2].legacyIndex == 1);
    CHECK(pool[2].sdrPath == L"C:\\luts\\mon1.cube");
}

TEST_CASE("Pool: a [Display] section without identity is kept, not discarded") {
    TempIni ini;
    WritePrivateProfileStringW(L"Display0", L"LUT_SDR", L"C:\\luts\\x.cube", ini.c_str());
    std::vector<MonitorSettings> pool;
    LoadMonitorSettingsPool(pool, ini.c_str());
    REQUIRE(pool.size() == 1);
    CHECK(pool[0].slot == 0);
    CHECK(pool[0].identity.empty());
    CHECK(pool[0].sdrPath == L"C:\\luts\\x.cube");
}

// Integration through the real INI path (next to the test executable). Only runs
// when no real INI is there, so a developer's config is never clobbered.
namespace {
struct AppIniGuard {
    std::wstring path = GetIniPath();
    bool usable = GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES;
    ~AppIniGuard() { if (usable) _wremove(path.c_str()); }
};
DisplayIdentity AsusId() {
    DisplayIdentity d;
    d.devicePath = L"\\\\?\\DISPLAY#AUS322A#5&14ca04b&2&UID4353#{guid}";
    d.edidId = L"AUS322A-S4LMSB007317";
    d.edidIdSerial = L"335544320";
    d.friendlyName = L"PA32UCXR";
    return d;
}
}  // namespace

TEST_CASE("LoadSettings/SaveSettings: [General] HdrDither defaults on and round-trips") {
    AppIniGuard guard;
    if (!guard.usable) { MESSAGE("skipped: an INI already exists next to the test executable"); return; }
    const wchar_t* ini = guard.path.c_str();
    g_gui.monitors.clear();
    g_gui.monitorSettings.clear();
    g_gui.parkedSettings.clear();
    WritePrivateProfileStringW(L"General", L"StartMinimized", L"false", ini);   // an INI without the key
    g_hdrDither = false;
    LoadSettings();
    CHECK(g_hdrDither.load() == true);                  // absent -> on (the new dither is the default)
    g_hdrDither = false;
    SaveSettings();
    wchar_t buf[16] = {};
    GetPrivateProfileStringW(L"General", L"HdrDither", L"", buf, 16, ini);
    CHECK(std::wstring(buf) == L"false");
    g_hdrDither = true;
    LoadSettings();
    CHECK(g_hdrDither.load() == false);                 // the kill switch survives a restart
    g_hdrDither = true;
}

TEST_CASE("LoadSettings/SaveSettings: [General] FaldFlankFadeForce (the removed flank fade's) loads cleanly and the next save deletes it") {
    AppIniGuard guard;
    if (!guard.usable) { MESSAGE("skipped: an INI already exists next to the test executable"); return; }
    const wchar_t* ini = guard.path.c_str();
    g_gui.monitors.clear();
    g_gui.monitorSettings.clear();
    g_gui.parkedSettings.clear();
    WritePrivateProfileStringW(L"General", L"StartMinimized", L"false", ini);
    WritePrivateProfileStringW(L"General", L"FaldFlankFadeForce", L"true", ini);   // the owner's 3.0 INI has it
    WritePrivateProfileStringW(L"General", L"FaldCoreForce", L"true", ini);        // a key that stays (read, never written)
    LoadSettings();
    CHECK(g_faldCoreForce.load());
    SaveSettings();
    wchar_t buf[16] = {};
    GetPrivateProfileStringW(L"General", L"FaldFlankFadeForce", L"<absent>", buf, 16, ini);
    CHECK(std::wstring(buf) == L"<absent>");
    GetPrivateProfileStringW(L"General", L"FaldCoreForce", L"<absent>", buf, 16, ini);
    CHECK(std::wstring(buf) == L"true");
    g_faldCoreForce = false;
}

TEST_CASE("INI free text: plain ASCII stays readable, anything else round-trips through an ASCII escape") {
    CHECK(EncodeIniText(L"Desk left") == L"Desk left");
    CHECK(EncodeIniText(L"") == L"");
    const std::wstring nordic = L"\x00C1g\x00FAst's \x00DE\x00F3r";   // non-ASCII letters
    const std::wstring enc = EncodeIniText(nordic);
    CHECK(enc.compare(0, 3, L"u8:") == 0);
    for (wchar_t c : enc) CHECK((c >= 0x20 && c <= 0x7E));
    CHECK(DecodeIniText(enc) == nordic);
    const std::wstring emoji = L"TV \xD83D\xDCFA";                       // a surrogate pair
    CHECK(DecodeIniText(EncodeIniText(emoji)) == emoji);
    CHECK(DecodeIniText(EncodeIniText(L" padded ")) == L" padded ");     // ends kept
    CHECK(DecodeIniText(EncodeIniText(L"u8:literal")) == L"u8:literal"); // the prefix itself is escaped
    CHECK(DecodeIniText(EncodeIniText(L"100%")) == L"100%");
    CHECK(DecodeIniText(L"Plain name") == L"Plain name");               // written by an older build
    CHECK(DecodeIniText(L"u8:bad%G1") == L"u8:bad%G1");                 // not ours: unchanged
    CHECK(DecodeIniText(L"u8:cut%4") == L"u8:cut%4");
}

TEST_CASE("LoadSettings/SaveSettings: [UI] DlcFolder, reminder and theme default, round-trip and clear") {
    AppIniGuard guard;
    if (!guard.usable) { MESSAGE("skipped: an INI already exists next to the test executable"); return; }
    const wchar_t* ini = guard.path.c_str();
    g_gui.monitors.clear();
    g_gui.monitorSettings.clear();
    g_gui.parkedSettings.clear();
    WritePrivateProfileStringW(L"General", L"StartMinimized", L"false", ini);   // an INI without [UI]
    g_dlcFolder = L"stale";
    LoadSettings();
    CHECK(g_dlcFolder.empty());
    CHECK(g_recalReminderDays == 90);                   // absent -> 90 days
    g_recalReminderDays = 0;                            // off survives a round trip
    SaveSettings();
    g_recalReminderDays = 7;
    LoadSettings();
    CHECK(g_recalReminderDays == 0);
    WritePrivateProfileStringW(L"UI", L"RecalReminderDays", L"-5", ini);
    LoadSettings();
    CHECK(g_recalReminderDays == 90);                   // nonsense -> the default
    CHECK(g_uiTheme == 0);                              // absent -> dark
    wchar_t buf0[MAX_PATH] = {};
    g_uiTheme = 2;
    SaveSettings();
    GetPrivateProfileStringW(L"UI", L"Theme", L"", buf0, MAX_PATH, ini);
    CHECK(std::wstring(buf0) == L"light");
    g_uiTheme = 0;
    LoadSettings();
    CHECK(g_uiTheme == 2);
    WritePrivateProfileStringW(L"UI", L"Theme", L"GRAY", ini);
    LoadSettings();
    CHECK(g_uiTheme == 1);                              // case-insensitive
    WritePrivateProfileStringW(L"UI", L"Theme", L"sepia", ini);
    LoadSettings();
    CHECK(g_uiTheme == 0);                              // unknown -> dark
    g_dlcFolder = L"D:\\Calibration\\DLC";
    SaveSettings();
    wchar_t buf[MAX_PATH] = {};
    g_dlcFolder.clear();
    LoadSettings();
    CHECK(g_dlcFolder == L"D:\\Calibration\\DLC");
    g_dlcFolder.clear();
    SaveSettings();                                     // empty folder: the key goes
    GetPrivateProfileStringW(L"UI", L"DlcFolder", L"<absent>", buf, MAX_PATH, ini);
    CHECK(std::wstring(buf) == L"<absent>");
    // The folder auto-detect last found DLC in: absent = none, round-trips, empty = the key goes.
    CHECK(g_dlcFolderLast.empty());
    g_dlcFolderLast = L"E:\\Tools\\DLC";
    SaveSettings();
    g_dlcFolderLast.clear();
    LoadSettings();
    CHECK(g_dlcFolderLast == L"E:\\Tools\\DLC");
    CHECK(g_dlcFolder.empty());                         // the setting stays unset: only what was found is remembered
    g_dlcFolderLast.clear();
    SaveSettings();
    GetPrivateProfileStringW(L"UI", L"DlcFolderLast", L"<absent>", buf, MAX_PATH, ini);
    CHECK(std::wstring(buf) == L"<absent>");
}

// 3.0.0 kept the choice between this interface and the classic window in [UI] Interface. The classic window is gone: an
// INI that chose it loads like any other (every other setting as saved) and the key is deleted on the next save.
TEST_CASE("LoadSettings/SaveSettings: an INI naming the classic interface loads, and the key is deleted on save") {
    AppIniGuard guard;
    if (!guard.usable) { MESSAGE("skipped: an INI already exists next to the test executable"); return; }
    const wchar_t* ini = guard.path.c_str();
    g_gui.monitors.clear();
    g_gui.monitorSettings.clear();
    g_gui.parkedSettings.clear();
    for (const wchar_t* chosen : { L"classic", L"CLASSIC", L"new" }) {
        WritePrivateProfileStringW(L"UI", L"Interface", chosen, ini);
        WritePrivateProfileStringW(L"UI", L"Theme", L"gray", ini);
        WritePrivateProfileStringW(L"General", L"StartMinimized", L"true", ini);
        g_uiTheme = 0;
        g_startMinimized.store(false);
        LoadSettings();
        CHECK(g_uiTheme == 1);                          // the rest of [UI] and [General] as saved
        CHECK(g_startMinimized.load());
        SaveSettings();
        wchar_t buf[32] = {};
        GetPrivateProfileStringW(L"UI", L"Interface", L"<absent>", buf, 32, ini);
        CHECK(std::wstring(buf) == L"<absent>");
        GetPrivateProfileStringW(L"UI", L"Theme", L"", buf, 32, ini);
        CHECK(std::wstring(buf) == L"gray");
        GetPrivateProfileStringW(L"General", L"StartMinimized", L"", buf, 32, ini);
        CHECK(_wcsicmp(buf, L"true") == 0);
    }
    g_uiTheme = 0;
    g_startMinimized.store(false);
}

TEST_CASE("LoadSettings/SaveSettings: legacy sections migrate to identity sections once matched") {
    AppIniGuard guard;
    if (!guard.usable) { MESSAGE("skipped: an INI already exists next to the test executable"); return; }
    const wchar_t* ini = guard.path.c_str();

    WritePrivateProfileStringW(L"Monitor0", L"LUT_SDR", L"C:\\luts\\asus.cube", ini);
    {
        MHCSettings hdr;
        hdr.enabled = true;
        hdr.profilePath = L"C:\\color\\DesktopLUT_Mon1_HDR_2.icm";
        hdr.desktopGammaEnabled = true;
        hdr.whiteBalanceEnabled = true;
        hdr.baseGrayscale.pointCount = 20;
        hdr.baseGrayscale.initLinear();
        SaveMHCSettings(L"Monitor1", L"HDR_", hdr, ini);
    }

    // No live monitors in the test process: everything loads parked, nothing attaches.
    g_gui.monitors.clear();
    g_gui.monitorSettings.clear();
    g_gui.parkedSettings.clear();
    LoadSettings();
    CHECK(g_gui.monitorSettings.empty());
    REQUIRE(g_gui.parkedSettings.size() == 2);
    CHECK(g_gui.parkedSettings[0].legacyIndex == 0);
    CHECK(g_gui.parkedSettings[1].legacyIndex == 1);
    CHECK(g_gui.parkedSettings[1].hdrMHC.profileName == L"DesktopLUT_Mon1_HDR_2.icm");
    // Nothing is live, so a parked display's DG must not switch the global mode on.
    CHECK(g_userDesktopGammaMode.load() == false);

    // Saving with nothing claimed leaves the legacy sections untouched and writes no Display section.
    SaveSettings();
    CHECK(EnumerateSavedSectionIndices(kDisplaySectionPrefix, ini).empty());
    REQUIRE(EnumerateSavedSectionIndices(kLegacySectionPrefix, ini).size() == 2);

    // The ASUS shows up at index 0: it adopts [Monitor0]; the LG's [Monitor1] stays parked.
    LiveDisplay asus;
    asus.hmon = (HMONITOR)1;
    asus.identity = AsusId();
    asus.identified = true;
    MonitorMatchResult r = MatchMonitorSettings({ asus }, g_gui.monitorSettings, g_gui.parkedSettings);
    g_gui.monitorSettings = r.live;
    g_gui.parkedSettings = r.parked;
    REQUIRE(g_gui.monitorSettings.size() == 1);
    CHECK(g_gui.monitorSettings[0].sdrPath == L"C:\\luts\\asus.cube");
    CHECK(g_gui.monitorSettings[0].legacyIndex == 0);
    CHECK(g_gui.monitorSettings[0].slot == 0);

    SaveSettings();
    auto display = EnumerateSavedSectionIndices(kDisplaySectionPrefix, ini);
    REQUIRE(display.size() == 1);
    CHECK(display[0] == 0);
    // [Monitor0] is kept on disk (the user's original copy) but marked; [Monitor1] still waits.
    auto legacy = EnumerateSavedSectionIndices(kLegacySectionPrefix, ini);
    REQUIRE(legacy.size() == 2);
    {
        wchar_t mark[64] = {};
        GetPrivateProfileStringW(L"Monitor0", L"Migrated", L"", mark, 64, ini);
        CHECK(std::wstring(mark) == L"Display0");
        GetPrivateProfileStringW(L"Monitor0", L"LUT_SDR", L"", mark, 64, ini);
        CHECK(std::wstring(mark) == L"C:\\luts\\asus.cube");
        GetPrivateProfileStringW(L"Monitor1", L"Migrated", L"", mark, 64, ini);
        CHECK(std::wstring(mark).empty());
        GetPrivateProfileStringW(L"General", L"IniVersion", L"", mark, 64, ini);
        CHECK(std::wstring(mark) == std::to_wstring(kIniVersion));
    }
    CHECK(g_gui.monitorSettings[0].legacyIndex == -1);

    wchar_t buf[512] = {};
    GetPrivateProfileStringW(L"Display0", L"EdidId", L"", buf, 512, ini);
    CHECK(std::wstring(buf) == L"AUS322A-S4LMSB007317");
    GetPrivateProfileStringW(L"Display0", L"DevicePath", L"", buf, 512, ini);
    CHECK(std::wstring(buf) == L"\\\\?\\DISPLAY#AUS322A#5&14ca04b&2&UID4353#{guid}");
    GetPrivateProfileStringW(L"Display0", L"LUT_SDR", L"", buf, 512, ini);
    CHECK(std::wstring(buf) == L"C:\\luts\\asus.cube");

    // Reload from disk: the identity section and the unclaimed legacy one both come back; the
    // marked [Monitor0] is skipped (never adopted twice).
    g_gui.monitors.clear();
    g_gui.monitorSettings.clear();
    g_gui.parkedSettings.clear();
    LoadSettings();
    REQUIRE(g_gui.parkedSettings.size() == 2);
    CHECK(g_gui.parkedSettings[0].slot == 0);
    CHECK(g_gui.parkedSettings[0].identity.edidId == L"AUS322A-S4LMSB007317");
    CHECK(g_gui.parkedSettings[0].identity.edidIdSerial == L"335544320");
    CHECK(g_gui.parkedSettings[0].sdrPath == L"C:\\luts\\asus.cube");
    CHECK(g_gui.parkedSettings[1].legacyIndex == 1);
    CHECK(g_gui.parkedSettings[1].hdrMHC.desktopGammaEnabled == true);

    g_gui.monitorSettings.clear();
    g_gui.parkedSettings.clear();
}

TEST_CASE("SaveSettings: parked displays are written, anonymous entries are not") {
    AppIniGuard guard;
    if (!guard.usable) { MESSAGE("skipped: an INI already exists next to the test executable"); return; }
    const wchar_t* ini = guard.path.c_str();

    MonitorSettings parkedLg;
    parkedLg.identity.devicePath = L"\\\\?\\DISPLAY#GSM84CD#5&14ca04b&2&UID4352#{guid}";
    parkedLg.identity.edidId = L"GSM84CD-16843009";
    parkedLg.identity.friendlyName = L"LG TV SSCR2";
    parkedLg.slot = 4;
    parkedLg.hdrMHC.whiteBalanceEnabled = true;
    parkedLg.hdrMHC.baseGrayscale.pointCount = 20;
    parkedLg.hdrMHC.baseGrayscale.initLinear();
    parkedLg.sdrMHC.baseGrayscale.pointCount = 20;
    parkedLg.sdrMHC.baseGrayscale.initLinear();

    MonitorSettings anonymous;   // identity query never succeeded for this live display
    anonymous.sdrPath = L"C:\\luts\\unknown.cube";

    g_gui.monitors.clear();
    g_gui.monitorSettings = { anonymous };
    g_gui.parkedSettings = { parkedLg };
    SaveSettings();

    auto display = EnumerateSavedSectionIndices(kDisplaySectionPrefix, ini);
    REQUIRE(display.size() == 1);
    CHECK(display[0] == 4);
    wchar_t buf[64] = {};
    GetPrivateProfileStringW(L"Display4", L"HDR_MHCWhiteBalanceEnabled", L"", buf, 64, ini);
    CHECK(std::wstring(buf) == L"true");

    g_gui.monitorSettings.clear();
    g_gui.parkedSettings.clear();
}

TEST_CASE("MHC settings: a corrupt correction-grayscale slot is reset like the base slot (T5.5)") {
    TempIni ini;
    WritePrivateProfileStringW(L"Display0", L"SDR_MHCCorrGSPoints", L"10", ini.c_str());
    WritePrivateProfileStringW(L"Display0", L"SDR_MHCCorrGSData",
                               L"0;0.1;nan;0.3;0.4;0.5;0.6;0.7;0.8;1", ini.c_str());
    WritePrivateProfileStringW(L"Display0", L"SDR_MHCCorrGSDevR", L"1;1;1;1;1;1;1;1;1;1e9", ini.c_str());
    WritePrivateProfileStringW(L"Display0", L"SDR_MHCCorrGSDevG", L"1;1;1;abc;1;1;1;1;1;1", ini.c_str());
    WritePrivateProfileStringW(L"Display0", L"SDR_MHCCorrGSDevB", L"1;1;1;1;1;1;1;1;1;0.95", ini.c_str());
    MHCSettings mhc;
    LoadMHCSettings(L"Display0", L"SDR_", mhc, ini.c_str());
    const auto& gs = mhc.correctionGrayscale;
    REQUIRE(gs.pointCount == 10);
    REQUIRE(gs.points.size() == 10);
    CHECK(gs.points[3] == doctest::Approx((3.0f / 9.0f) * (3.0f / 9.0f)));   // SDR identity (t^2), not NaN
    CHECK(gs.rgbDeviations[0][9] == 1.0f);                                    // 1e9 gain rejected
    CHECK(gs.rgbDeviations[1][3] == 1.0f);                                    // "abc" not read as 0
    CHECK(gs.rgbDeviations[2][9] == doctest::Approx(0.95f));                  // valid channel kept
}

TEST_CASE("Pool: a legacy section marked Migrated is never loaded (adopted twice)") {
    TempIni ini;
    WritePrivateProfileStringW(L"Monitor0", L"LUT_SDR", L"C:\\luts\\old.cube", ini.c_str());
    WritePrivateProfileStringW(L"Monitor0", L"Migrated", L"Display2", ini.c_str());
    WritePrivateProfileStringW(L"Monitor1", L"LUT_SDR", L"C:\\luts\\lg.cube", ini.c_str());
    std::vector<MonitorSettings> pool;
    LoadMonitorSettingsPool(pool, ini.c_str());
    REQUIRE(pool.size() == 1);
    CHECK(pool[0].legacyIndex == 1);
    CHECK(pool[0].sdrPath == L"C:\\luts\\lg.cube");
}

TEST_CASE("Pool: a [Display] section cut short before its identity keys does not shadow the legacy one") {
    // The identity keys are the commit marker (written last). A save that died after the payload
    // leaves an identity-less [Display0]: it must not match anything, must keep its slot number,
    // and the untouched legacy section must still be adopted.
    TempIni ini;
    WritePrivateProfileStringW(L"Display0", L"LUT_SDR", L"C:\\luts\\asus.cube", ini.c_str());
    WritePrivateProfileStringW(L"Monitor0", L"LUT_SDR", L"C:\\luts\\asus.cube", ini.c_str());
    std::vector<MonitorSettings> pool;
    LoadMonitorSettingsPool(pool, ini.c_str());
    REQUIRE(pool.size() == 2);

    LiveDisplay asus;
    asus.hmon = (HMONITOR)1;
    asus.identity.devicePath = L"\\\\?\\DISPLAY#AUS322A#5&14ca04b&2&UID4353#{guid}";
    asus.identity.edidId = L"AUS322A-S4LMSB007317";
    asus.identified = true;
    MonitorMatchResult r = MatchMonitorSettings({ asus }, {}, pool);
    REQUIRE(r.live.size() == 1);
    CHECK(r.live[0].legacyIndex == 0);            // adopted the legacy section
    CHECK(r.live[0].sdrPath == L"C:\\luts\\asus.cube");
    CHECK(r.live[0].slot == 1);                   // slot 0 still belongs to the orphan section
    REQUIRE(r.parked.size() == 1);
    CHECK(r.parked[0].slot == 0);
    CHECK(r.parked[0].identity.empty());
}

TEST_CASE("Pool: FirstSeen / LastSeen load with the identity keys") {
    TempIni ini;
    WritePrivateProfileStringW(L"Display5", L"DevicePath", L"\\\\?\\DISPLAY#GSM84CD#5&14ca04b&2&UID4352#{guid}", ini.c_str());
    WritePrivateProfileStringW(L"Display5", L"EdidId", L"GSM84CD-16843009", ini.c_str());
    WritePrivateProfileStringW(L"Display5", L"FirstSeen", L"2026-09-14", ini.c_str());
    WritePrivateProfileStringW(L"Display5", L"LastSeen", L"2026-10-01", ini.c_str());
    std::vector<MonitorSettings> pool;
    LoadMonitorSettingsPool(pool, ini.c_str());
    REQUIRE(pool.size() == 1);
    CHECK(pool[0].firstSeen == L"2026-09-14");
    CHECK(pool[0].lastSeen == L"2026-10-01");
}

TEST_CASE("TodayIsoDate: YYYY-MM-DD") {
    std::wstring d = TodayIsoDate();
    REQUIRE(d.size() == 10);
    CHECK(d[4] == L'-');
    CHECK(d[7] == L'-');
    for (int i : { 0, 1, 2, 3, 5, 6, 8, 9 }) CHECK(iswdigit(d[i]));
}

TEST_CASE("SaveSettings: live displays are stamped LastSeen today, parked ones keep their date") {
    AppIniGuard guard;
    if (!guard.usable) { MESSAGE("skipped: an INI already exists next to the test executable"); return; }
    const wchar_t* ini = guard.path.c_str();

    MonitorSettings live;
    live.identity = AsusId();
    live.slot = 0;
    live.firstSeen = L"2026-09-14";
    live.lastSeen = L"2026-09-20";
    MonitorSettings parked;
    parked.identity.devicePath = L"\\\\?\\DISPLAY#GSM84CD#5&14ca04b&2&UID4352#{guid}";
    parked.identity.edidId = L"GSM84CD-16843009";
    parked.slot = 1;
    parked.lastSeen = L"2026-09-30";

    g_gui.monitors.clear();
    g_gui.monitorSettings = { live };
    g_gui.parkedSettings = { parked };
    SaveSettings();

    wchar_t buf[64] = {};
    GetPrivateProfileStringW(L"Display0", L"LastSeen", L"", buf, 64, ini);
    CHECK(std::wstring(buf) == TodayIsoDate());
    GetPrivateProfileStringW(L"Display0", L"FirstSeen", L"", buf, 64, ini);
    CHECK(std::wstring(buf) == L"2026-09-14");
    GetPrivateProfileStringW(L"Display1", L"LastSeen", L"", buf, 64, ini);
    CHECK(std::wstring(buf) == L"2026-09-30");
    CHECK(g_gui.monitorSettings[0].lastSeen == TodayIsoDate());

    g_gui.monitorSettings.clear();
    g_gui.parkedSettings.clear();
}


TEST_CASE("Processing predicates: MHC-only needs no processing but counts as a correction") {
    g_gui.monitorSettings.clear();
    const bool dg = g_userDesktopGammaMode.load();
    g_userDesktopGammaMode = false;

    MonitorSettings mhcOnly;
    mhcOnly.sdrMHC.enabled = true;
    g_gui.monitorSettings = { mhcOnly };
    CHECK_FALSE(MonitorNeedsProcessing(mhcOnly));
    CHECK_FALSE(AnyMonitorNeedsProcessing());
    CHECK(AnyMonitorHasCorrections());          // auto-start runs the MHC startup hygiene

    MonitorSettings lut;
    lut.hdrPath = L"C:\\luts\\x.cube";
    g_gui.monitorSettings = { mhcOnly, lut };
    CHECK(AnyMonitorNeedsProcessing());

    MonitorSettings none;
    g_gui.monitorSettings = { none };
    CHECK_FALSE(AnyMonitorHasCorrections());
    g_userDesktopGammaMode = true;              // desktop gamma is global
    CHECK(AnyMonitorHasCorrections());
    CHECK(AnyMonitorNeedsProcessing());

    g_userDesktopGammaMode = dg;
    g_gui.monitorSettings.clear();
}

namespace {

// Saves and restores the globals the processing predicates read.
struct PredicateGlobalsGuard {
    bool hook = g_dwmHookMode.load();
    bool dg = g_userDesktopGammaMode.load();
    bool analysis = g_analysisEnabled.load();
    std::vector<HMONITOR> monitors = g_gui.monitors;
    PredicateGlobalsGuard() {
        g_userDesktopGammaMode = false;
        g_analysisEnabled = false;
        g_gui.monitorSettings.clear();
    }
    ~PredicateGlobalsGuard() {
        g_dwmHookMode = hook;
        g_userDesktopGammaMode = dg;
        g_analysisEnabled = analysis;
        g_gui.monitors = monitors;
        g_gui.monitorSettings.clear();
    }
};

const wchar_t* kHdrPanel = L"C:\\panels\\pa32ucxr_fald_panel.bin";
const wchar_t* kSdrPanel = L"C:\\panels\\pa32ucxr_sdr_fald_panel.bin";

}  // namespace

// A display whose only correction is the FALD layer never got the DWM hook: MonitorNeedsProcessing counted
// FALD only in overlay mode (from when the layer was overlay-only), so StartProcessing, the hook watchdog and
// the live-layer reconcile (all built on DesiredDwmHookStagingSet) filtered it out, although the DLL runs
// exactly that setup. Hook mode: the layer on with that mode's panel file. Overlay: the switch alone, as
// before. And in hook mode the overlay stays down for it: the hook runs the layer.
TEST_CASE("Processing predicates: the FALD layer needs processing in both engines; hook mode needs its panel file") {
    PredicateGlobalsGuard guard;
    REQUIRE_FALSE(g_gui.processingThread.joinable());   // HasActiveShaderCorrections then checks the settings
    REQUIRE_FALSE(g_mhcEditDialogOpen.load());

    MonitorSettings fald;      // HDR row on, with its panel file; nothing else
    fald.hdrColorCorrection.fald.enabled = true;
    fald.hdrColorCorrection.fald.paramsPath = kHdrPanel;
    MonitorSettings sdrFald;   // SDR (ACM) row alone
    sdrFald.sdrColorCorrection.fald.enabled = true;
    sdrFald.sdrColorCorrection.fald.paramsPath = kSdrPanel;
    MonitorSettings noFile;    // on without a panel file (an old INI; the GUI refuses to switch it on so)
    noFile.hdrColorCorrection.fald.enabled = true;
    MonitorSettings off;       // panel file set, layer off
    off.hdrColorCorrection.fald.paramsPath = kHdrPanel;
    MonitorSettings crossed;   // HDR row on, only the SDR row has a file: the rows are per mode
    crossed.hdrColorCorrection.fald.enabled = true;
    crossed.sdrColorCorrection.fald.paramsPath = kSdrPanel;

    SUBCASE("hook mode") {
        g_dwmHookMode = true;
        CHECK(MonitorNeedsProcessing(fald));
        CHECK(MonitorNeedsProcessing(sdrFald));
        CHECK_FALSE(MonitorNeedsProcessing(noFile));
        CHECK_FALSE(MonitorNeedsProcessing(off));
        CHECK_FALSE(MonitorNeedsProcessing(crossed));

        g_gui.monitorSettings = { fald };
        CHECK(AnyMonitorNeedsProcessing());     // startup, display change, topology tick and reconcile start it
        CHECK(AnyMonitorHasCorrections());
        CHECK_FALSE(HasActiveShaderCorrections());           // no overlay, no analysis-only thread
        CHECK_FALSE(EvalNonAnalysisShaderCorrections());

        g_gui.monitorSettings = { sdrFald };
        CHECK_FALSE(HasActiveShaderCorrections());
        CHECK_FALSE(EvalNonAnalysisShaderCorrections());

        g_gui.monitorSettings = { off, noFile, crossed };
        CHECK_FALSE(AnyMonitorNeedsProcessing());
    }
    SUBCASE("overlay mode: the switch alone, as before") {
        g_dwmHookMode = false;
        CHECK(MonitorNeedsProcessing(fald));
        CHECK(MonitorNeedsProcessing(sdrFald));
        CHECK(MonitorNeedsProcessing(noFile));
        CHECK(MonitorNeedsProcessing(crossed));
        CHECK_FALSE(MonitorNeedsProcessing(off));

        g_gui.monitorSettings = { fald };
        CHECK(HasActiveShaderCorrections());
        CHECK(EvalNonAnalysisShaderCorrections());
    }
}

// Desktop gamma configured but toggled off by its hotkey (the hotkey flips only the in-memory flag): the
// running pipeline hosts that hotkey, so the reconcile counts the persisted setting. StartProcessing filtered
// displays by MonitorNeedsProcessing (the in-memory flag), so any restart in that state (a re-staged hook, a
// cleared cube, an engine switch) ended stopped with the hotkey unregistered, and every later reconcile asked
// for a start that started nothing. A start now runs exactly when the live layers are needed.
TEST_CASE("Processing predicates: configured desktop gamma keeps the pipeline and its hotkey through a restart") {
    PredicateGlobalsGuard guard;   // g_userDesktopGammaMode false: toggled off
    MonitorSettings dg;            // desktop gamma configured (HDR MHC), nothing else
    dg.hdrMHC.desktopGammaEnabled = true;
    MonitorSettings plain;         // nothing at all
    g_gui.monitorSettings = { dg, plain };
    CHECK_FALSE(AnyMonitorNeedsProcessing());
    CHECK(LiveLayersNeeded());
    std::vector<MonitorLUTConfig> configs = BuildPipelineConfigs();   // what StartProcessing builds
    REQUIRE(configs.size() == 2);                                     // every display, as with the mode on
    CHECK(configs[0].monitorIndex == 0);
    CHECK(configs[1].monitorIndex == 1);

    // Not configured anywhere: nothing to run (the MHC-only path).
    g_gui.monitorSettings = { plain };
    CHECK_FALSE(LiveLayersNeeded());
    CHECK(BuildPipelineConfigs().empty());

    // A start builds a pipeline exactly when the live layers are needed, in both engines; without desktop
    // gamma, exactly the displays that need processing join.
    MonitorSettings cube;
    cube.sdrPath = L"C:\\luts\\x.cube";
    for (int bits = 0; bits < 16; bits++) {
        const bool hook = bits & 1, dgOn = bits & 2, dgConfigured = bits & 4, withCube = bits & 8;
        CAPTURE(bits);
        g_dwmHookMode = hook;
        g_userDesktopGammaMode = dgOn;
        MonitorSettings first = plain;
        first.hdrMHC.desktopGammaEnabled = dgConfigured;
        g_gui.monitorSettings = { first, withCube ? cube : plain };
        configs = BuildPipelineConfigs();
        CHECK(!configs.empty() == LiveLayersNeeded());
        CHECK(LiveLayersNeeded() == (dgOn || dgConfigured || withCube));
        const size_t expected = (dgOn || dgConfigured) ? 2u : (withCube ? 1u : 0u);
        CHECK(configs.size() == expected);
        if (expected == 1) CHECK(configs[0].sdrLutPath == cube.sdrPath);
    }
}

// The staging set StartProcessing injects, the watchdog re-injects and the reconcile compares against the
// resident hook. Only GetMonitorInfo on the primary display: nothing is injected.
TEST_CASE("DesiredDwmHookStagingSet: a FALD-only display is staged with its panel files") {
    PredicateGlobalsGuard guard;
    HMONITOR primary = MonitorFromPoint(POINT{ 0, 0 }, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi = { sizeof(mi) };
    if (!primary || !GetMonitorInfo(primary, &mi)) { MESSAGE("skipped: no display to stage"); return; }
    g_gui.monitors = { primary };
    g_dwmHookMode = true;

    MonitorSettings ms;
    ms.hdrColorCorrection.fald.enabled = true;
    ms.hdrColorCorrection.fald.paramsPath = kHdrPanel;
    ms.sdrColorCorrection.fald.paramsPath = kSdrPanel;   // SDR row off

    g_gui.monitorSettings = { ms };
    std::vector<DwmHookMonitorLUT> set = DesiredDwmHookStagingSet();
    REQUIRE(set.size() == 1);
    CHECK(set[0].left == mi.rcMonitor.left);
    CHECK(set[0].top == mi.rcMonitor.top);
    CHECK(set[0].sdrLutPath.empty());
    CHECK(set[0].hdrLutPath.empty());
    CHECK(set[0].hdrFaldPath == kHdrPanel);
    CHECK(set[0].sdrFaldPath == kSdrPanel);   // staged too: switching that row on rides the shared config

    // The set is the displays with hook work (MonitorNeedsDwmHook, a panel file is enough); whether the
    // pipeline runs at all is MonitorNeedsProcessing's call. Once it runs for another display, a layer
    // switched on later rides the shared config.
    SUBCASE("layer off, nothing else: staged, but nothing needs the pipeline") {
        g_gui.monitorSettings[0].hdrColorCorrection.fald.enabled = false;
        CHECK(DesiredDwmHookStagingSet().size() == 1);
        CHECK_FALSE(AnyMonitorNeedsProcessing());
    }
    SUBCASE("on without its own panel file: staged for the other row's file, nothing needs the pipeline") {
        g_gui.monitorSettings[0].hdrColorCorrection.fald.paramsPath.clear();
        CHECK(DesiredDwmHookStagingSet().size() == 1);
        CHECK_FALSE(AnyMonitorNeedsProcessing());
    }
    SUBCASE("no panel file on either row: no hook work") {
        g_gui.monitorSettings[0].hdrColorCorrection.fald.paramsPath.clear();
        g_gui.monitorSettings[0].sdrColorCorrection.fald.paramsPath.clear();
        CHECK(DesiredDwmHookStagingSet().empty());
    }
    SUBCASE("layer off beside a cube: the panel files still ride along") {
        g_gui.monitorSettings[0].hdrColorCorrection.fald.enabled = false;
        g_gui.monitorSettings[0].hdrPath = L"C:\\luts\\x.cube";
        set = DesiredDwmHookStagingSet();
        REQUIRE(set.size() == 1);
        CHECK(set[0].hdrFaldPath == kHdrPanel);
        CHECK(set[0].sdrFaldPath == kSdrPanel);
    }
}

TEST_CASE("MHC settings: profiles baked by older white-balance maths are forgotten / re-baked once") {
    auto writeSection = [](const wchar_t* ini, const wchar_t* wx, const wchar_t* rev) {
        WritePrivateProfileStringW(L"Display0", L"SDR_MHCEnabled", L"true", ini);
        WritePrivateProfileStringW(L"Display0", L"SDR_MHCProfilePath", L"C:\\color\\DesktopLUT_Mon0_SDR_P1_1.icm", ini);
        WritePrivateProfileStringW(L"Display0", L"SDR_MHCWhiteBalanceEnabled", L"true", ini);
        WritePrivateProfileStringW(L"Display0", L"SDR_MHCWhiteBalanceWx", wx, ini);
        WritePrivateProfileStringW(L"Display0", L"SDR_MHCWhiteBalanceWy", L"0.3585", ini);
        WritePrivateProfileStringW(L"Display0", L"SDR_MHCActivePerm", L"1", ini);   // PERM_WB
        WritePrivateProfileStringW(L"Display0", L"SDR_MHCPermPath1", L"C:\\color\\DesktopLUT_Mon0_SDR_P1_1.icm", ini);
        WritePrivateProfileStringW(L"Display0", L"SDR_MHCPermPath5", L"C:\\color\\DesktopLUT_Mon0_SDR_P5_1.icm", ini);
        if (rev) WritePrivateProfileStringW(L"Display0", L"SDR_MHCMatrixRev", rev, ini);
    };
    {   // older build (no stamp), D50 white balance: cached variants forgotten, active one re-baked
        TempIni ini;
        writeSection(ini.c_str(), L"0.3457", nullptr);
        MHCSettings mhc;
        LoadMHCSettings(L"Display0", L"SDR_", mhc, ini.c_str());
        CHECK(mhc.matrixRebakePending);
        CHECK_FALSE(mhc.permNames[1].empty());    // the active profile stays associated until re-baked
        CHECK(mhc.permNames[5].empty());          // other variants re-baked on demand
        // A save before the re-bake keeps the old revision on disk
        SaveMHCSettings(L"Display0", L"SDR_", mhc, ini.c_str());
        CHECK(GetPrivateProfileIntW(L"Display0", L"SDR_MHCMatrixRev", 0, ini.c_str()) == 1);
        mhc.matrixRebakePending = false;
        SaveMHCSettings(L"Display0", L"SDR_", mhc, ini.c_str());
        CHECK(GetPrivateProfileIntW(L"Display0", L"SDR_MHCMatrixRev", 0, ini.c_str()) == kMhcMatrixRev);
    }
    {   // current stamp: nothing to do
        TempIni ini;
        writeSection(ini.c_str(), L"0.3457", L"2");
        MHCSettings mhc;
        LoadMHCSettings(L"Display0", L"SDR_", mhc, ini.c_str());
        CHECK_FALSE(mhc.matrixRebakePending);
        CHECK_FALSE(mhc.permNames[5].empty());
    }
    {   // white balance at D65 moves nothing: old profiles are still exact
        TempIni ini;
        writeSection(ini.c_str(), L"0.3127", nullptr);
        WritePrivateProfileStringW(L"Display0", L"SDR_MHCWhiteBalanceWy", L"0.3290", ini.c_str());
        MHCSettings mhc;
        LoadMHCSettings(L"Display0", L"SDR_", mhc, ini.c_str());
        CHECK_FALSE(mhc.matrixRebakePending);
        CHECK_FALSE(mhc.permNames[5].empty());
    }
}

// An upgrade from a release that predates the HDR matrix basis (v2.2.0): its HDR profiles carry no stamp, and
// builds before revision 3 stamped them "2" without re-baking. A variant baked by this build (reported peak,
// desktop gamma, a stage bypass) uses the current maths, so the active profile is re-baked once — white balance
// or not. The cached variants stay until that re-bake succeeds (it drops them): with the source file missing
// nothing can be re-baked, and the old set must keep working.
TEST_CASE("MHC settings: an HDR profile below matrix revision 3 is re-baked once, whatever its white balance") {
    auto writeSection = [](const wchar_t* ini, const wchar_t* rev) {
        WritePrivateProfileStringW(L"Display0", L"HDR_MHCEnabled", L"true", ini);
        WritePrivateProfileStringW(L"Display0", L"HDR_MHCProfilePath", L"C:\\color\\DesktopLUT_Mon0_HDR_P0_1.icm", ini);
        WritePrivateProfileStringW(L"Display0", L"HDR_MHCActivePerm", L"0", ini);
        WritePrivateProfileStringW(L"Display0", L"HDR_MHCPermPath0", L"C:\\color\\DesktopLUT_Mon0_HDR_P0_1.icm", ini);
        WritePrivateProfileStringW(L"Display0", L"HDR_MHCPermPath2", L"C:\\color\\DesktopLUT_Mon0_HDR_P2_1.icm", ini);
        if (rev) WritePrivateProfileStringW(L"Display0", L"HDR_MHCMatrixRev", rev, ini);
    };
    {   // no stamp, white balance off: the active one is re-baked, the cache waits for it
        TempIni ini;
        writeSection(ini.c_str(), nullptr);
        MHCSettings mhc;
        LoadMHCSettings(L"Display0", L"HDR_", mhc, ini.c_str());
        CHECK(mhc.matrixRebakePending);
        CHECK_FALSE(mhc.permNames[0].empty());    // stays associated until re-baked
        CHECK_FALSE(mhc.permNames[2].empty());    // dropped by the re-bake itself, not by the load
        SaveMHCSettings(L"Display0", L"HDR_", mhc, ini.c_str());   // a save before the re-bake keeps it owed
        CHECK(GetPrivateProfileIntW(L"Display0", L"HDR_MHCMatrixRev", 0, ini.c_str()) == 1);
        MHCSettings again;
        LoadMHCSettings(L"Display0", L"HDR_", again, ini.c_str());
        CHECK(again.matrixRebakePending);
        again.matrixRebakePending = false;
        SaveMHCSettings(L"Display0", L"HDR_", again, ini.c_str());
        CHECK(GetPrivateProfileIntW(L"Display0", L"HDR_MHCMatrixRev", 0, ini.c_str()) == kMhcMatrixRev);
        MHCSettings done;
        LoadMHCSettings(L"Display0", L"HDR_", done, ini.c_str());
        CHECK_FALSE(done.matrixRebakePending);
    }
    {   // stamped 2 by a build that never re-baked HDR: owed too, and a save keeps the 2 until it is done
        TempIni ini;
        writeSection(ini.c_str(), L"2");
        MHCSettings mhc;
        LoadMHCSettings(L"Display0", L"HDR_", mhc, ini.c_str());
        CHECK(mhc.matrixRebakePending);
        CHECK_FALSE(mhc.permNames[2].empty());
        SaveMHCSettings(L"Display0", L"HDR_", mhc, ini.c_str());
        CHECK(GetPrivateProfileIntW(L"Display0", L"HDR_MHCMatrixRev", 0, ini.c_str()) == 2);
    }
    {   // unstamped with a white balance that moves white: the older rule forgets the cache as well
        TempIni ini;
        writeSection(ini.c_str(), nullptr);
        WritePrivateProfileStringW(L"Display0", L"HDR_MHCWhiteBalanceEnabled", L"true", ini.c_str());
        WritePrivateProfileStringW(L"Display0", L"HDR_MHCWhiteBalanceWx", L"0.3457", ini.c_str());
        WritePrivateProfileStringW(L"Display0", L"HDR_MHCWhiteBalanceWy", L"0.3585", ini.c_str());
        MHCSettings mhc;
        LoadMHCSettings(L"Display0", L"HDR_", mhc, ini.c_str());
        CHECK(mhc.matrixRebakePending);           // HDR: owed even though the active variant has no PERM_WB
        CHECK(mhc.permNames[2].empty());
    }
    {   // current stamp: nothing to do, the cache stays
        TempIni ini;
        writeSection(ini.c_str(), L"3");
        MHCSettings mhc;
        LoadMHCSettings(L"Display0", L"HDR_", mhc, ini.c_str());
        CHECK_FALSE(mhc.matrixRebakePending);
        CHECK_FALSE(mhc.permNames[2].empty());
    }
    {   // no profile installed: nothing to re-bake
        TempIni ini;
        WritePrivateProfileStringW(L"Display0", L"HDR_MHCEnabled", L"false", ini.c_str());
        MHCSettings mhc;
        LoadMHCSettings(L"Display0", L"HDR_", mhc, ini.c_str());
        CHECK_FALSE(mhc.matrixRebakePending);
    }
    {   // the same unstamped section in SDR without white balance: SDR's maths is unchanged, nothing to do
        TempIni ini;
        WritePrivateProfileStringW(L"Display0", L"SDR_MHCEnabled", L"true", ini.c_str());
        WritePrivateProfileStringW(L"Display0", L"SDR_MHCProfilePath", L"C:\\color\\DesktopLUT_Mon0_SDR_P0_1.icm", ini.c_str());
        WritePrivateProfileStringW(L"Display0", L"SDR_MHCActivePerm", L"0", ini.c_str());
        WritePrivateProfileStringW(L"Display0", L"SDR_MHCPermPath0", L"C:\\color\\DesktopLUT_Mon0_SDR_P0_1.icm", ini.c_str());
        WritePrivateProfileStringW(L"Display0", L"SDR_MHCPermPath4", L"C:\\color\\DesktopLUT_Mon0_SDR_P4_1.icm", ini.c_str());
        MHCSettings mhc;
        LoadMHCSettings(L"Display0", L"SDR_", mhc, ini.c_str());
        CHECK_FALSE(mhc.matrixRebakePending);
        CHECK_FALSE(mhc.permNames[4].empty());
    }
}

// T1.4: a display with only the HDR tonemapper (no .cube) needs the DWM hook — it used to be left out
// of the injection list, so hook mode showed "Active (DWM Hook)" and tonemapped nothing.
TEST_CASE("MonitorNeedsDwmHook: cube, FALD panel file or the HDR tonemapper, regardless of the live mode") {
    MonitorSettings ms;
    CHECK_FALSE(MonitorNeedsDwmHook(ms.sdrPath, ms.hdrPath, ms.sdrColorCorrection, ms.hdrColorCorrection));

    SUBCASE("HDR tonemapper alone") {
        ms.hdrColorCorrection.tonemap.enabled = true;
        CHECK(MonitorNeedsDwmHook(ms.sdrPath, ms.hdrPath, ms.sdrColorCorrection, ms.hdrColorCorrection));
    }
    SUBCASE("an SDR-side tonemap flag is not hook work (the tonemapper is HDR-only)") {
        ms.sdrColorCorrection.tonemap.enabled = true;
        CHECK_FALSE(MonitorNeedsDwmHook(ms.sdrPath, ms.hdrPath, ms.sdrColorCorrection, ms.hdrColorCorrection));
    }
    SUBCASE("a cube on either side") {
        ms.sdrPath = L"sdr.cube";
        CHECK(MonitorNeedsDwmHook(ms.sdrPath, ms.hdrPath, ms.sdrColorCorrection, ms.hdrColorCorrection));
        ms.sdrPath.clear();
        ms.hdrPath = L"hdr.cube";
        CHECK(MonitorNeedsDwmHook(ms.sdrPath, ms.hdrPath, ms.sdrColorCorrection, ms.hdrColorCorrection));
    }
    SUBCASE("a FALD panel file, switched on or not") {
        ms.hdrColorCorrection.fald.paramsPath = L"panel.fld";
        ms.hdrColorCorrection.fald.enabled = false;
        CHECK(MonitorNeedsDwmHook(ms.sdrPath, ms.hdrPath, ms.sdrColorCorrection, ms.hdrColorCorrection));
    }
    SUBCASE("overlay-only corrections are not hook work") {
        ms.sdrColorCorrection.primariesEnabled = true;
        ms.hdrColorCorrection.grayscale.enabled = true;
        CHECK_FALSE(MonitorNeedsDwmHook(ms.sdrPath, ms.hdrPath, ms.sdrColorCorrection, ms.hdrColorCorrection));
    }
}

// T2.16: the teardown pumps messages while it joins threads and ejects the hook; a timer, display
// change or replayed intent arriving then must not start processing again.
TEST_CASE("StartProcessing is a no-op once the app teardown began") {
    REQUIRE_FALSE(g_gui.isRunning);
    g_appShuttingDown.store(true);
    StartProcessing();
    const bool running = g_gui.isRunning;
    const bool threadStarted = g_gui.processingThread.joinable();
    const bool inTransition = IsProcessingTransitionActive();
    g_appShuttingDown.store(false);
    CHECK_FALSE(running);
    CHECK_FALSE(threadStarted);
    CHECK_FALSE(inTransition);
}

// ============================================================================
// INI precision and batched saves (2026-10-14 live test: 4-decimal floats, 3–5 s saves)
// ============================================================================

namespace {
std::string ReadFileBytes(const std::wstring& path) {
    FILE* f = nullptr;
    if (_wfopen_s(&f, path.c_str(), L"rb") != 0 || !f) return {};
    std::string s;
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) s.append(buf, n);
    fclose(f);
    return s;
}

float ParseIniFloat(const std::wstring& s) { return (float)_wcstod_l(s.c_str(), nullptr, GetCLocale()); }

std::wstring Old4(float v) {   // what every build before 3.0 wrote
    wchar_t buf[32];
    _swprintf_s_l(buf, _countof(buf), L"%.4f", GetCLocale(), v);
    return buf;
}

// Holds the file open without write sharing: any write attempt fails while it lives.
struct WriteLock {
    HANDLE h;
    explicit WriteLock(const wchar_t* path)
        : h(CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr)) {}
    ~WriteLock() { if (h != INVALID_HANDLE_VALUE) CloseHandle(h); }
};
}  // namespace

TEST_CASE("FormatIniFloat: the old 4-decimal spelling where it is exact, otherwise a round-trip-exact one") {
    CHECK(FormatIniFloat(0.3127f) == L"0.3127");
    CHECK(FormatIniFloat(1700.0f) == L"1700.0000");
    CHECK(FormatIniFloat(1.0f) == L"1.0000");
    CHECK(FormatIniFloat(0.0f) == L"0.0000");
    CHECK(FormatIniFloat(-0.25f) == L"-0.2500");
    // Values the 4 decimals cannot hold come back as the same float.
    const float hard[] = { 1.0f / 31.0f, (1.0f / 31.0f) * (1.0f / 31.0f), 1729.26294f, 0.0001234f, 3.0e-7f,
                           2.0f / 3.0f, 9999.99902f, -0.000061035f };
    for (float v : hard) {
        const std::wstring s = FormatIniFloat(v);
        CHECK(ParseIniFloat(s) == v);
        CHECK(s.find(L',') == std::wstring::npos);   // locale-independent
    }
    // Every float the 4-decimal format wrote reads back unchanged and keeps its spelling (no INI churn on upgrade).
    for (int i = 0; i <= 20000; i += 7) {
        const std::wstring old = Old4((float)(i / 10000.0));
        CHECK(FormatIniFloat(ParseIniFloat(old)) == old);
    }
}

TEST_CASE("WritePrivateProfileFloat and the primaries round-trip exactly") {
    TempIni ini;
    const float v = 1.0f / 31.0f;
    WritePrivateProfileFloat(L"P", L"v", v, ini.c_str());
    CHECK(GetPrivateProfileFloat(L"P", L"v", -1.0f, ini.c_str()) == v);
    MHCSettings mhc;
    mhc.customPrimaries.Rx = 0.69283712f;
    mhc.customPrimaries.Ry = 0.30271846f;
    mhc.whiteBalanceWx = 0.31271003f;
    SaveMHCSettings(L"D", L"HDR_", mhc, ini.c_str());
    MHCSettings back;
    LoadMHCSettings(L"D", L"HDR_", back, ini.c_str());
    CHECK(back.customPrimaries.Rx == mhc.customPrimaries.Rx);
    CHECK(back.customPrimaries.Ry == mhc.customPrimaries.Ry);
    CHECK(back.whiteBalanceWx == mhc.whiteBalanceWx);
}

TEST_CASE("Grayscale points and gains survive the INI bit for bit") {
    TempIni ini;
    MHCSettings mhc;
    mhc.correctionGrayscale.pointCount = 32;
    mhc.correctionGrayscale.initLinearPQ();
    mhc.correctionGrayscale.enabled = true;
    mhc.correctionGrayscale.points[7] *= 1.0037f;                 // a fine-tune level
    mhc.correctionGrayscale.rgbDeviations[0][7] = 1.00123457f;    // a fine-tune balance
    SaveMHCSettings(L"D", L"HDR_", mhc, ini.c_str());
    MHCSettings back;
    LoadMHCSettings(L"D", L"HDR_", back, ini.c_str());
    REQUIRE(back.correctionGrayscale.points.size() == 32);
    for (int i = 0; i < 32; i++) CHECK(back.correctionGrayscale.points[i] == mhc.correctionGrayscale.points[i]);
    CHECK(back.correctionGrayscale.rgbDeviations[0][7] == mhc.correctionGrayscale.rgbDeviations[0][7]);
}

TEST_CASE("RestoreLegacyIdentityPoints: 4-decimal neutral points become exact, edits stay") {
    for (bool hdr : { false, true }) {
        for (int n : { 10, 20, 32 }) {
            GrayscaleSettings exact;
            exact.pointCount = n;
            if (hdr) exact.initLinearPQ(); else exact.initLinear();
            GrayscaleSettings legacy = exact;
            for (float& p : legacy.points) p = ParseIniFloat(Old4(p));   // what an older build wrote and read back
            legacy.points[n / 2] = exact.points[n / 2] * 1.02f;           // a real edit (2 %) stays
            CHECK(RestoreLegacyIdentityPoints(legacy, hdr) > 0);
            for (int i = 0; i < n; i++) {
                if (i == n / 2) CHECK(legacy.points[i] == exact.points[i] * 1.02f);
                else CHECK(legacy.points[i] == exact.points[i]);
            }
            CHECK(RestoreLegacyIdentityPoints(legacy, hdr) == 0);   // idempotent
        }
    }
}

TEST_CASE("LoadMHCSettings: a pre-3.0 INI's neutral fine-tune loads as the exact identity") {
    TempIni ini;
    // The SDR point 1 of 32 an older build wrote as 0.0010 read 3.9 % low in the editor.
    WritePrivateProfileStringW(L"D", L"SDR_MHCCorrGSEnabled", L"true", ini.c_str());
    WritePrivateProfileStringW(L"D", L"SDR_MHCCorrGSPoints", L"32", ini.c_str());
    std::wstring data;
    for (int i = 0; i < 32; i++) {
        const float t = (float)i / 31.0f;
        data += (i ? L"; " : L"") + Old4(t * t);
    }
    WritePrivateProfileStringW(L"D", L"SDR_MHCCorrGSData", data.c_str(), ini.c_str());
    MHCSettings mhc;
    LoadMHCSettings(L"D", L"SDR_", mhc, ini.c_str());
    REQUIRE(mhc.correctionGrayscale.points.size() == 32);
    for (int i = 0; i < 32; i++) {
        const float t = (float)i / 31.0f;
        CHECK(mhc.correctionGrayscale.points[i] == t * t);
    }
}

TEST_CASE("LoadMHCSettings: in an INI this build wrote, a point at such a spelling is a level the user set") {
    // +0.13 % on HDR point 1 of 32 is exactly 0.0323f: written as "0.0323" (it round-trips), it must load as is.
    TempIni ini;
    WritePrivateProfileStringW(L"General", L"IniVersion", std::to_wstring(kIniVersion).c_str(), ini.c_str());
    MHCSettings mhc;
    mhc.correctionGrayscale.enabled = true;
    mhc.correctionGrayscale.pointCount = 32;
    mhc.correctionGrayscale.initLinearPQ();
    mhc.correctionGrayscale.points[1] = ParseIniFloat(L"0.0323");
    SaveMHCSettings(L"D", L"HDR_", mhc, ini.c_str());
    MHCSettings back;
    LoadMHCSettings(L"D", L"HDR_", back, ini.c_str());
    REQUIRE(back.correctionGrayscale.points.size() == 32);
    CHECK(back.correctionGrayscale.points[1] == ParseIniFloat(L"0.0323"));
    CHECK(back.correctionGrayscale.points[1] != 1.0f / 31.0f);
}

TEST_CASE("IniWriteBatch: values already stored are not written at all") {
    TempIni ini;
    MonitorSettings ms;
    ms.sdrPath = L"C:\\luts\\a.cube";
    ms.hdrColorCorrection.tonemap.targetPeakNits = 1700.0f;
    ms.hdrMHC.correctionGrayscale.pointCount = 32;
    ms.hdrMHC.correctionGrayscale.initLinearPQ();
    SaveMonitorSettings(L"Display0", ms, ini.c_str());
    const std::string before = ReadFileBytes(ini.path);
    REQUIRE_FALSE(before.empty());
    {
        // A batched save of the same settings hands the profile API no write at all.
        const uint64_t writes = IniWritesIssued();
        IniWriteBatch batch(ini.path);
        SaveMonitorSettings(L"Display0", ms, ini.c_str());
        WritePrivateProfileFloat(L"Display0", L"HDR_TonemapTargetPeak", 1700.0f, ini.c_str());
        CHECK(IniWritesIssued() == writes);
    }
    CHECK(ReadFileBytes(ini.path) == before);
    // A changed value goes through in ONE atomic write on flush, and only when dirty.
    {
        const uint64_t writes = IniWritesIssued();
        {
            IniWriteBatch batch(ini.path);
            ms.hdrColorCorrection.tonemap.targetPeakNits = 1600.0f;
            SaveMonitorSettings(L"Display0", ms, ini.c_str());
        }
        CHECK(IniWritesIssued() == writes + 1);
    }
    CHECK(GetPrivateProfileFloat(L"Display0", L"HDR_TonemapTargetPeak", 0.0f, ini.c_str()) == 1600.0f);
    MonitorSettings back;
    LoadMonitorSettings(L"Display0", back, ini.c_str());
    CHECK(back.sdrPath == ms.sdrPath);
}

TEST_CASE("IniWriteBatch: a write that failed is retried by the next one") {
    TempIni ini;
    WritePrivateProfileFloat(L"S", L"k", 1.0f, ini.c_str());
    IniWriteBatch batch(ini.path);
    {
        WriteLock lock(ini.c_str());
        WritePrivateProfileFloat(L"S", L"k", 2.0f, ini.c_str());
        CHECK_FALSE(batch.Flush());   // refused: the file is locked; original untouched on disk
    }
    CHECK(GetPrivateProfileFloat(L"S", L"k", 0.0f, ini.c_str()) == 1.0f);
    CHECK(batch.AnyWriteFailed());   // SaveSettings then knows the flush failed
    WritePrivateProfileFloat(L"S", L"k", 2.0f, ini.c_str());       // retry after lock clears
    CHECK(batch.Flush());
    CHECK(GetPrivateProfileFloat(L"S", L"k", 0.0f, ini.c_str()) == 2.0f);
}

TEST_CASE("Atomic UTF-8 INI: preserves comments, deletes sections, handles UTF-16 LE legacy input") {
    TempIni ini;
    // Seed with UTF-16 LE BOM + comments + two sections
    {
        const std::wstring content = L"; top comment\r\n[Keep]\r\nKey=Hello\r\n[Drop]\r\nA=1\r\nB=2\r\n";
        std::ofstream f(ini.path, std::ios::binary);
        const unsigned char bom[2] = { 0xFF, 0xFE };
        f.write(reinterpret_cast<const char*>(bom), 2);
        f.write(reinterpret_cast<const char*>(content.data()), static_cast<std::streamsize>(content.size() * 2));
    }
    CHECK(GetPrivateProfileFloat(L"Drop", L"A", 0.0f, ini.c_str()) == 1.0f);
    CHECK(DeleteIniSection(L"Drop", ini.c_str()));
    CHECK(GetPrivateProfileFloat(L"Drop", L"A", -1.0f, ini.c_str()) == -1.0f);
    const std::string saved = ReadFileBytes(ini.path);
    CHECK(saved.find("; top comment") != std::string::npos);
    CHECK(saved.find("Key=Hello") != std::string::npos);
    CHECK(saved.find("[Drop]") == std::string::npos);
}

TEST_CASE("ForgetParkedDisplay removes parked entry & INI section and refuses live displays") {
    struct ExeIniGuard {
        std::wstring path = GetIniPath();
        ExeIniGuard() { _wremove(path.c_str()); }
        ~ExeIniGuard() { _wremove(path.c_str()); }
    } guard;
    g_gui.monitors.clear();
    g_gui.monitorSettings.clear();
    g_gui.parkedSettings.clear();

    MonitorSettings live;
    live.slot = 0;
    live.identity.devicePath = L"\\\\?\\DISPLAY#LIVE0#1";
    live.identity.friendlyName = L"Live Panel";
    MonitorSettings parked;
    parked.slot = 1;
    parked.identity.devicePath = L"\\\\?\\DISPLAY#OLD1#1";
    parked.identity.friendlyName = L"Old Panel";
    g_gui.monitorSettings.push_back(live);
    g_gui.parkedSettings.push_back(parked);
    SaveSettings();
    REQUIRE(EnumerateSavedSectionIndices(kDisplaySectionPrefix, guard.path.c_str()).size() == 2);

    // Refuses live slot 0
    auto refuse = act::ForgetParkedDisplay(0, L"Live Panel", /*cleanupColorProfiles=*/false);
    CHECK_FALSE(refuse.ok());
    CHECK(g_gui.monitorSettings.size() == 1);

    // Forgets parked slot 1
    auto ok = act::ForgetParkedDisplay(1, L"Old Panel", /*cleanupColorProfiles=*/false);
    CHECK(ok.ok());
    CHECK(ok.changed);
    CHECK(g_gui.parkedSettings.empty());
    const auto slotsAfter = EnumerateSavedSectionIndices(kDisplaySectionPrefix, guard.path.c_str());
    REQUIRE(slotsAfter.size() == 1);
    CHECK(slotsAfter[0] == 0);

    // Idempotent second call
    auto again = act::ForgetParkedDisplay(1, L"Old Panel", /*cleanupColorProfiles=*/false);
    CHECK(again.ok());
    CHECK_FALSE(again.changed);

    g_gui.monitorSettings.clear();
    g_gui.parkedSettings.clear();
}

TEST_CASE("IniWriteBatch: a batch whose writes all landed reports none failed") {
    TempIni ini;
    IniWriteBatch batch(ini.path);
    WritePrivateProfileFloat(L"S", L"k", 1.0f, ini.c_str());
    WritePrivateProfileFloat(L"S", L"k", 1.0f, ini.c_str());   // skipped
    CHECK_FALSE(batch.AnyWriteFailed());
}

TEST_CASE("IniDocument: leading-zero decimals, duplicate sections, and CR/CRLF line endings") {
    ini_file::IniDocument doc;
    // Bare \r, \r\r\n, duplicate [Dup] section (first wins), leading-zero decimal + 0x hex
    const std::wstring raw =
        L"[Num]\r"
        L"Days=090\r\r\n"
        L"Idle=0500\n"
        L"Hex=0x20\r\n"
        L"[Dup]\r\n"
        L"Key=first\r\n"
        L"[Dup]\r\n"
        L"Key=second\r\n"
        L"OnlySecond=ignored\r\n";
    REQUIRE(doc.LoadFromText(raw));
    CHECK(doc.GetInt(L"Num", L"Days", -1) == 90);
    CHECK(doc.GetInt(L"Num", L"Idle", -1) == 500);
    CHECK(doc.GetInt(L"Num", L"Hex", -1) == 32);
    CHECK(doc.GetString(L"Dup", L"Key", L"") == L"first");
    CHECK_FALSE(doc.HasKey(L"Dup", L"OnlySecond"));
}

TEST_CASE("LoadMHCSettings: a pre-identity [Monitor<N>] section is an older build's, whatever IniVersion says") {
    // Adopted after this build's first save (the display came later): the file says 3, the section was never rewritten.
    TempIni ini;
    WritePrivateProfileStringW(L"General", L"IniVersion", std::to_wstring(kIniVersion).c_str(), ini.c_str());
    std::wstring data;
    for (int i = 0; i < 32; i++) {
        const float t = (float)i / 31.0f;
        data += (i ? L"; " : L"") + Old4(t * t);
    }
    for (const wchar_t* section : { L"Monitor1", L"Display1" }) {
        WritePrivateProfileStringW(section, L"SDR_MHCCorrGSEnabled", L"true", ini.c_str());
        WritePrivateProfileStringW(section, L"SDR_MHCCorrGSPoints", L"32", ini.c_str());
        WritePrivateProfileStringW(section, L"SDR_MHCCorrGSData", data.c_str(), ini.c_str());
    }
    MHCSettings legacy, current;
    LoadMHCSettings(L"Monitor1", L"SDR_", legacy, ini.c_str());
    LoadMHCSettings(L"Display1", L"SDR_", current, ini.c_str());
    REQUIRE(legacy.correctionGrayscale.points.size() == 32);
    REQUIRE(current.correctionGrayscale.points.size() == 32);
    CHECK(legacy.correctionGrayscale.points[1] == (1.0f / 31.0f) * (1.0f / 31.0f));   // restored
    CHECK(current.correctionGrayscale.points[1] == ParseIniFloat(Old4((1.0f / 31.0f) * (1.0f / 31.0f))));   // as written
}

TEST_CASE("IniWriteBatch: a removal is never skipped for a key the section read may have missed") {
    // A section past the profile API's 32,767-character limit can come back cut short: the key at its end is not in
    // what the batch read, and a removal of it must still reach the file (a cleared display name, a forgotten profile
    // variant, the DLC folder going back to automatic would otherwise come back at the next start).
    TempIni ini;
    const std::wstring filler(200, L'x');
    for (int i = 0; i < 200; i++)   // ~42,000 characters before the key
        WritePrivateProfileStringW(L"Big", (L"Filler" + std::to_wstring(i)).c_str(), filler.c_str(), ini.c_str());
    WritePrivateProfileStringW(L"Big", L"HDR_FaldGlowFill", L"true", ini.c_str());
    {
        IniWriteBatch batch(ini.path);
        SaveMonitorSettings(L"Big", MonitorSettings(), ini.c_str());   // removes the glow fill's dead keys
    }
    wchar_t after[16] = {};
    GetPrivateProfileStringW(L"Big", L"HDR_FaldGlowFill", L"<absent>", after, 16, ini.c_str());
    CHECK(std::wstring(after) == L"<absent>");
}

TEST_CASE("IniWriteBatch: a batch inside a batch for the same file shares its cache") {
    TempIni ini;
    WritePrivateProfileFloat(L"S", L"k", 1.0f, ini.c_str());
    {
        IniWriteBatch outer(ini.path);
        WritePrivateProfileFloat(L"S", L"k", 1.0f, ini.c_str());     // the outer read sees 1
        {
            IniWriteBatch inner(ini.path);
            WritePrivateProfileFloat(L"S", L"k", 2.0f, ini.c_str());
        }
        WritePrivateProfileFloat(L"S", L"k", 1.0f, ini.c_str());     // must not be skipped as "already stored"
    }
    CHECK(GetPrivateProfileFloat(L"S", L"k", 0.0f, ini.c_str()) == 1.0f);
}

TEST_CASE("IniWriteBatch: the saved file is byte-identical to unbatched writes") {
    // Two saves in a row (the second changes, removes and adds keys) through the batch and straight through.
    auto run = [](const std::wstring& path, bool batched) {
        _wremove(path.c_str());
        // Keys the writers delete (the glow fill's dead switches, a bypass variant no longer cached), in another case.
        WritePrivateProfileStringW(L"Display0", L"HDR_FaldGlowFill", L"true", path.c_str());
        WritePrivateProfileStringW(L"display0", L"hdr_mhcpermpath9", L"C:\\x.icm", path.c_str());
        WritePrivateProfileStringW(L"Display0", L"UserKeptKey", L"kept", path.c_str());
        MonitorSettings ms;
        ms.sdrPath = L"C:\\luts\\a.cube";
        ms.hdrMHC.correctionGrayscale.pointCount = 32;
        ms.hdrMHC.correctionGrayscale.initLinearPQ();
        ms.hdrMHC.permPaths[9] = L"C:\\x.icm";
        std::unique_ptr<IniWriteBatch> batch;
        if (batched) batch = std::make_unique<IniWriteBatch>(path);
        SaveMonitorSettings(L"Display0", ms, path.c_str());
        ms.sdrPath.clear();
        ms.hdrMHC.permPaths[9].clear();
        ms.hdrMHC.permPaths[12] = L"C:\\y.icm";
        ms.hdrMHC.correctionGrayscale.points[3] *= 1.01f;
        ms.windowsToneMap = WindowsToneMap::Bypass;
        SaveMonitorSettings(L"Display0", ms, path.c_str());
        batch.reset();
        return ReadFileBytes(path);
    };
    wchar_t tmp[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    const std::wstring a = std::wstring(tmp) + L"desktoplut_test_batch_a_" + std::to_wstring(GetCurrentProcessId()) + L".ini";
    const std::wstring b = std::wstring(tmp) + L"desktoplut_test_batch_b_" + std::to_wstring(GetCurrentProcessId()) + L".ini";
    const std::string direct = run(a, false), batched = run(b, true);
    _wremove(a.c_str());
    _wremove(b.c_str());
    REQUIRE_FALSE(direct.empty());
    CHECK(batched == direct);
    CHECK(direct.find("FaldGlowFill") == std::string::npos);
    CHECK(direct.find("UserKeptKey=kept") != std::string::npos);
}

// The FALD A/B hotkey: an INI from before it gets it OFF with the key F (nobody gets a new global hotkey), and a
// user's choice survives a restart.
TEST_CASE("LoadSettings/SaveSettings: [General] HotkeyFaldEnabled / HotkeyFaldKey default off + F and round-trip") {
    AppIniGuard guard;
    if (!guard.usable) { MESSAGE("skipped: an INI already exists next to the test executable"); return; }
    const wchar_t* ini = guard.path.c_str();
    g_gui.monitors.clear();
    g_gui.monitorSettings.clear();
    g_gui.parkedSettings.clear();
    WritePrivateProfileStringW(L"General", L"StartMinimized", L"false", ini);   // an INI without either key
    g_hotkeyFaldEnabled = true;
    g_hotkeyFaldKey = 'Q';
    LoadSettings();
    CHECK(g_hotkeyFaldEnabled.load() == false);
    CHECK(g_hotkeyFaldKey.load() == 'F');
    CHECK(g_hotkeyHdrKey.load() == 'Z');   // the other hotkeys keep their own defaults
    // The defaults are written as such.
    SaveSettings();
    wchar_t buf[16] = {};
    GetPrivateProfileStringW(L"General", L"HotkeyFaldEnabled", L"<absent>", buf, 16, ini);
    CHECK(std::wstring(buf) == L"false");
    GetPrivateProfileStringW(L"General", L"HotkeyFaldKey", L"<absent>", buf, 16, ini);
    CHECK(std::wstring(buf) == L"F");
    // A non-default choice round-trips.
    g_hotkeyFaldEnabled = true;
    g_hotkeyFaldKey = 'J';
    SaveSettings();
    g_hotkeyFaldEnabled = false;
    g_hotkeyFaldKey = 'F';
    LoadSettings();
    CHECK(g_hotkeyFaldEnabled.load() == true);
    CHECK(g_hotkeyFaldKey.load() == 'J');
    // A key that is no letter falls back to F; a lower-case letter is taken in upper case.
    WritePrivateProfileStringW(L"General", L"HotkeyFaldKey", L"7", ini);
    LoadSettings();
    CHECK(g_hotkeyFaldKey.load() == 'F');
    WritePrivateProfileStringW(L"General", L"HotkeyFaldKey", L"k", ini);
    LoadSettings();
    CHECK(g_hotkeyFaldKey.load() == 'K');
    g_hotkeyFaldEnabled = false;
    g_hotkeyFaldKey = 'F';
}

TEST_CASE("FALD hotkey: toggles only on an FP16 live display with a panel file, never during a calibration") {
    using act::FaldHotkey;
    CHECK(act::DecideFaldHotkey(true, false, true, true, true) == FaldHotkey::Toggle);
    CHECK(act::DecideFaldHotkey(true, false, true, true, false) == FaldHotkey::NoPanelFile);
    CHECK(act::DecideFaldHotkey(true, false, true, false, true) == FaldHotkey::LegacySdr);
    CHECK(act::DecideFaldHotkey(true, false, false, false, true) == FaldHotkey::ModeUnknown);
    CHECK(act::DecideFaldHotkey(true, true, true, true, true) == FaldHotkey::Ignore);
    CHECK(act::DecideFaldHotkey(true, true, true, false, false) == FaldHotkey::Ignore);
    CHECK(act::DecideFaldHotkey(false, false, true, true, true) == FaldHotkey::Ignore);
}

TEST_CASE("FALD KEEP COPY: what counts as inside fald_panels, and the copy's file name") {
    const std::wstring folder = L"C:\\Tools\\DesktopLUT\\fald_panels";
    CHECK(act::IsPathInFolder(L"C:\\Tools\\DesktopLUT\\fald_panels\\pa32_hdr.bin", folder));
    CHECK(act::IsPathInFolder(L"c:/tools/desktoplut/FALD_PANELS/pa32_hdr.bin", folder));          // case, separators
    CHECK(act::IsPathInFolder(L"C:\\Tools\\DesktopLUT\\x\\..\\fald_panels\\.\\a.bin", folder));     // . and ..
    CHECK_FALSE(act::IsPathInFolder(L"C:\\Tools\\DesktopLUT\\fald_panels_old\\a.bin", folder));     // a sibling
    CHECK_FALSE(act::IsPathInFolder(L"C:\\Tools\\DesktopLUT\\fald_panels", folder));                // the folder itself
    CHECK_FALSE(act::IsPathInFolder(L"C:\\Tools\\DesktopLUT\\fald_panels\\..\\a.bin", folder));     // walks out
    CHECK_FALSE(act::IsPathInFolder(L"H:\\Projects\\DesktopLUT\\DLC\\results\\a.bin", folder));
    CHECK_FALSE(act::IsPathInFolder(L"", folder));
    CHECK_FALSE(act::IsPathInFolder(L"C:\\a.bin", L""));
    // The folder sits next to DesktopLUT.ini (the portable layout).
    const std::wstring ini = GetIniPath();
    const std::wstring local = act::FaldPanelsFolder();
    CHECK(local == ini.substr(0, ini.find_last_of(L"\\/") + 1) + L"fald_panels");
    CHECK(act::IsFaldPanelFileLocal(local + L"\\a.bin"));
    CHECK_FALSE(act::IsFaldPanelFileLocal(ini));
    // The copy keeps the file's own name; characters Windows refuses become '_'.
    CHECK(act::FaldPanelLocalFileName(L"H:\\DLC\\results\\fald_profile_pa32_HDR_2026-12-01\\pa32_HDR.bin") == L"pa32_HDR.bin");
    CHECK(act::FaldPanelLocalFileName(L"D:/x/y/panel v2.bin") == L"panel v2.bin");
    CHECK(act::FaldPanelLocalFileName(std::wstring(L"weird") + L'\x01' + L"name.bin") == L"weird_name.bin");
    CHECK(act::FaldPanelLocalFileName(L"C:\\x\\name.bin. ") == L"name.bin");
    CHECK(act::FaldPanelLocalFileName(L"C:\\x\\") == L"fald_panel.bin");
    CHECK(act::FaldPanelLocalFileName(L"") == L"fald_panel.bin");
}
