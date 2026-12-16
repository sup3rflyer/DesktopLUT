// DesktopLUT - settings.cpp
// INI settings persistence

#include "settings.h"
#include "ini_file.h"
#include "globals.h"
#include "monitor_identity.h"
#include "fald.h"    // FaldStarfieldClamp, the LED-lag helpers (shared/fald_temporal.h)
#include "displayconfig.h"   // IsValidSdrWhiteNits
#include "grayscale_validate.h"
#include "windows_tonemap.h"   // WindowsToneMapKey / ParseWindowsToneMap
#include "ui/ui_window.h"
#include <algorithm>
#include <atomic>
#include <cwchar>
#include <cwctype>
#include <cmath>
#include <iostream>
#include <locale.h>
#include <mutex>
#include <unordered_map>

// Cached C locale for locale-independent float parsing/writing.
// _wtof and swprintf_s use the thread locale which may use comma as decimal
// separator on European systems, breaking INI round-trips.
_locale_t GetCLocale() {
    static _locale_t loc = _create_locale(LC_ALL, "C");
    return loc;
}

std::wstring GetIniPath() {
    wchar_t exePath[MAX_PATH];
    GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    std::wstring path(exePath);
    size_t lastSlash = path.find_last_of(L"\\/");
    if (lastSlash != std::wstring::npos) {
        path = path.substr(0, lastSlash + 1);
    }
    return path + L"DesktopLUT.ini";
}

// ============================================================================
// SECTION: Atomic UTF-8 INI engine & batched reads/writes
// ============================================================================
// All settings reads and writes use ini_file::IniDocument (UTF-8, no 32 KB section
// limit, preserving comments and unknown keys). Writes go through SaveAtomic
// (temp file + FlushFileBuffers + MoveFileExW), so a crash or power loss never
// truncates DesktopLUT.ini. Inside an IniWriteBatch, all changes accumulate in
// memory and flush ONCE atomically if dirty (0 disk writes when unchanged).

namespace settings_detail {

struct IniWriteCache {
    std::wstring file;
    ini_file::IniDocument doc;
    bool loaded = false;
    bool dirty = false;
    bool failed = false;

    bool EnsureLoaded() {
        if (loaded) return doc.loadedOk;
        loaded = true;
        if (!doc.LoadFromFile(file)) {
            failed = true;
            return false;
        }
        return true;
    }
};

struct IniReadCache {
    std::wstring file;
    ini_file::IniDocument doc;
};

}  // namespace settings_detail

namespace {

using settings_detail::IniWriteCache;
using settings_detail::IniReadCache;

thread_local IniWriteCache* t_iniCache = nullptr;
thread_local IniReadCache* t_iniReadCache = nullptr;
std::atomic<uint64_t> g_iniWritesIssued{ 0 };
// Serializes all INI write paths (SaveSettings, SaveSettingsDeletingSection, DeleteIniSection,
// unbatched IniWriteString) so a concurrent delete/save can never clobber or resurrect sections.
std::recursive_mutex g_iniWriteMutex;

bool FlushWriteCache(IniWriteCache* cache) {
    if (!cache) return true;
    if (!cache->dirty) return !cache->failed;
    if (!cache->doc.loadedOk) {
        cache->failed = true;
        return false;
    }
    g_iniWritesIssued.fetch_add(1, std::memory_order_relaxed);
    if (cache->doc.SaveAtomic(cache->file)) {
        cache->dirty = false;
        cache->failed = false;
        return true;
    }
    cache->failed = true;
    return false;
}

std::wstring IniReadValue(const wchar_t* section, const wchar_t* key, const wchar_t* def, const wchar_t* file) {
    if (!section || !key || !file) return def ? def : L"";
    IniReadCache* rc = t_iniReadCache;
    if (rc && _wcsicmp(rc->file.c_str(), file) == 0) {
        return rc->doc.GetString(section, key, def);
    }
    ini_file::IniDocument doc;
    if (!doc.LoadFromFile(file)) return def ? def : L"";
    return doc.GetString(section, key, def);
}

DWORD IniGetStringW(const wchar_t* section, const wchar_t* key, const wchar_t* def,
                    wchar_t* outBuf, DWORD outCount, const wchar_t* file) {
    if (!outBuf || outCount == 0) return 0;
    const std::wstring val = IniReadValue(section, key, def, file);
    const size_t copyLen = (val.size() < static_cast<size_t>(outCount - 1)) ? val.size() : static_cast<size_t>(outCount - 1);
    if (copyLen > 0) wmemcpy(outBuf, val.data(), copyLen);
    outBuf[copyLen] = L'\0';
    return static_cast<DWORD>(copyLen);
}

UINT IniGetIntW(const wchar_t* section, const wchar_t* key, INT def, const wchar_t* file) {
    if (!section || !key || !file) return static_cast<UINT>(def);
    IniReadCache* rc = t_iniReadCache;
    if (rc && _wcsicmp(rc->file.c_str(), file) == 0) {
        return static_cast<UINT>(rc->doc.GetInt(section, key, def));
    }
    ini_file::IniDocument doc;
    if (!doc.LoadFromFile(file)) return static_cast<UINT>(def);
    return static_cast<UINT>(doc.GetInt(section, key, def));
}

// Every INI write of this file goes through here.
BOOL IniWriteString(const wchar_t* section, const wchar_t* key, const wchar_t* value, const wchar_t* file) {
    if (!section || !file) return FALSE;
    IniWriteCache* cache = t_iniCache;
    if (cache && _wcsicmp(cache->file.c_str(), file) == 0) {
        if (!cache->EnsureLoaded()) return FALSE;
        bool changed = false;
        if (!key) changed = cache->doc.DeleteSection(section);
        else if (!value) changed = cache->doc.DeleteKey(section, key);
        else changed = cache->doc.SetValue(section, key, value);
        if (changed) cache->dirty = true;
        return TRUE;
    }
    std::lock_guard<std::recursive_mutex> writeLock(g_iniWriteMutex);
    ini_file::IniDocument doc;
    if (!doc.LoadFromFile(file)) return FALSE;
    bool changed = false;
    if (!key) changed = doc.DeleteSection(section);
    else if (!value) changed = doc.DeleteKey(section, key);
    else changed = doc.SetValue(section, key, value);
    if (!changed) return TRUE;
    g_iniWritesIssued.fetch_add(1, std::memory_order_relaxed);
    return doc.SaveAtomic(file) ? TRUE : FALSE;
}

}  // namespace

IniWriteBatch::IniWriteBatch(const std::wstring& file) : m_prev(t_iniCache) {
    if (m_prev && _wcsicmp(m_prev->file.c_str(), file.c_str()) == 0) {
        m_prev = nullptr;
        return;
    }
    m_cache = new settings_detail::IniWriteCache();
    m_cache->file = file;
    t_iniCache = m_cache;
}

bool IniWriteBatch::Flush() {
    if (!m_cache) return true;   // joined an outer batch; outer owns flush
    return FlushWriteCache(m_cache);
}

IniWriteBatch::~IniWriteBatch() {
    if (!m_cache) return;   // joined an outer batch
    FlushWriteCache(m_cache);
    t_iniCache = m_prev;
    delete m_cache;
}

bool IniWriteBatch::AnyWriteFailed() const {
    const settings_detail::IniWriteCache* cache = m_cache ? m_cache : t_iniCache;
    return cache && cache->failed;
}

IniReadBatch::IniReadBatch(const std::wstring& file) : m_prev(t_iniReadCache) {
    if (m_prev && _wcsicmp(m_prev->file.c_str(), file.c_str()) == 0) {
        m_prev = nullptr;
        return;
    }
    m_cache = new settings_detail::IniReadCache();
    m_cache->file = file;
    m_cache->doc.LoadFromFile(file);
    t_iniReadCache = m_cache;
}

IniReadBatch::~IniReadBatch() {
    if (!m_cache) return;
    t_iniReadCache = m_prev;
    delete m_cache;
}

uint64_t IniWritesIssued() { return g_iniWritesIssued.load(std::memory_order_relaxed); }

bool DeleteIniSection(const wchar_t* section, const wchar_t* iniPath) {
    return IniWriteString(section, nullptr, nullptr, iniPath) != FALSE;
}

std::wstring FormatIniFloat(float value) {
    wchar_t buf[48];
    _swprintf_s_l(buf, _countof(buf), L"%.4f", GetCLocale(), value);
    // The 4-decimal form every earlier build wrote, when it reads back as the same float; otherwise the 9
    // significant digits that always do (a float written at 4 decimals lost the rest: a neutral grayscale point
    // at 1/31 read back 0.13 % off, an SDR one 3.9 % off, and the bake used the rounded value).
    if (std::isfinite(value) && (float)_wcstod_l(buf, nullptr, GetCLocale()) == value) return buf;
    _swprintf_s_l(buf, _countof(buf), L"%.9g", GetCLocale(), value);
    return buf;
}

void WritePrivateProfileFloat(const wchar_t* section, const wchar_t* key, float value, const wchar_t* file) {
    IniWriteString(section, key, FormatIniFloat(value).c_str(), file);
}

float GetPrivateProfileFloat(const wchar_t* section, const wchar_t* key, float def, const wchar_t* file) {
    wchar_t buf[32] = {};
    IniGetStringW(section, key, L"", buf, 32, file);
    if (buf[0] == L'\0') return def;
    // The whole value must be a finite number: a hand-edited "abc" used to parse as 0 (then
    // clamped to a nonsense-but-in-range value and applied, e.g. a 10-nit display peak).
    wchar_t* end = nullptr;
    double v = _wcstod_l(buf, &end, GetCLocale());
    if (end == buf) return def;
    while (*end == L' ' || *end == L'\t') end++;
    if (*end != L'\0' || !std::isfinite(v) || std::fabs(v) > 3.0e38) return def;
    return (float)v;
}

void WritePrivateProfileBool(const wchar_t* section, const wchar_t* key, bool value, const wchar_t* file) {
    IniWriteString(section, key, value ? L"true" : L"false", file);
}

bool GetPrivateProfileBool(const wchar_t* section, const wchar_t* key, bool def, const wchar_t* file) {
    wchar_t buf[16] = {};
    IniGetStringW(section, key, L"", buf, 16, file);
    if (buf[0] == L'\0') return def;
    // Accept "true", "1", "yes" as true; "false", "0", "no" as false (case-insensitive)
    if (_wcsicmp(buf, L"true") == 0 || wcscmp(buf, L"1") == 0 || _wcsicmp(buf, L"yes") == 0)
        return true;
    if (_wcsicmp(buf, L"false") == 0 || wcscmp(buf, L"0") == 0 || _wcsicmp(buf, L"no") == 0)
        return false;
    return def;
}

void WritePrivateProfileXY(const wchar_t* section, const wchar_t* key, float x, float y, const wchar_t* file) {
    IniWriteString(section, key, (FormatIniFloat(x) + L", " + FormatIniFloat(y)).c_str(), file);
}

// A ';'-separated float list (grayscale points, per-channel gains), each value as FormatIniFloat writes it.
static std::wstring JoinIniFloats(const std::vector<float>& values) {
    std::wstring out;
    for (size_t j = 0; j < values.size(); j++) {
        if (j > 0) out += L"; ";
        out += FormatIniFloat(values[j]);
    }
    return out;
}

bool GetPrivateProfileXY(const wchar_t* section, const wchar_t* key, float& x, float& y, const wchar_t* file) {
    wchar_t buf[64] = {};
    IniGetStringW(section, key, L"", buf, 64, file);
    if (buf[0] == L'\0') return false;
    // Parse "x, y" format
    wchar_t* comma = wcschr(buf, L',');
    if (!comma) return false;
    *comma = L'\0';
    wchar_t* endX = nullptr;
    wchar_t* endY = nullptr;
    double dx = _wcstod_l(buf, &endX, GetCLocale());
    double dy = _wcstod_l(comma + 1, &endY, GetCLocale());
    if (endX == buf || endY == comma + 1) return false;
    while (*endX == L' ' || *endX == L'\t') endX++;
    while (*endY == L' ' || *endY == L'\t') endY++;
    if (*endX != L'\0' || *endY != L'\0') return false;
    if (!std::isfinite(dx) || !std::isfinite(dy)) return false;
    // Validate: chromaticity coords must be in [0,1] with y > 0 (avoid div-by-zero in Bradford)
    if (dx < 0.0 || dx > 1.0 || dy < 0.001 || dy > 1.0) return false;
    x = (float)dx;
    y = (float)dy;
    return true;
}

const wchar_t* TonemapCurveToString(TonemapCurve curve) {
    switch (curve) {
        case TonemapCurve::BT2390:   return L"BT2390";
        case TonemapCurve::SoftClip: return L"SoftClip";
        case TonemapCurve::Reinhard: return L"Reinhard";
        case TonemapCurve::BT2446A:  return L"BT2446A";
        case TonemapCurve::HardClip: return L"HardClip";
        default:                     return L"BT2390";
    }
}

TonemapCurve StringToTonemapCurve(const wchar_t* str) {
    if (_wcsicmp(str, L"BT2390") == 0)   return TonemapCurve::BT2390;
    if (_wcsicmp(str, L"SoftClip") == 0) return TonemapCurve::SoftClip;
    if (_wcsicmp(str, L"Reinhard") == 0) return TonemapCurve::Reinhard;
    if (_wcsicmp(str, L"BT2446A") == 0)  return TonemapCurve::BT2446A;
    if (_wcsicmp(str, L"HardClip") == 0) return TonemapCurve::HardClip;
    return TonemapCurve::BT2390;
}

void SaveColorCorrectionSettings(const wchar_t* section, const wchar_t* prefix,
                                  const ColorCorrectionSettings& cc, const wchar_t* iniPath) {
    std::wstring p(prefix);
    // Primaries, grayscale, white balance, and desktop gamma are now in MHC settings.
    // Only tonemapping remains as a shader-level correction.
    bool isHDR = (p.find(L"HDR") != std::wstring::npos);
    if (isHDR) {
        WritePrivateProfileBool(section, (p + L"TonemapEnabled").c_str(), cc.tonemap.enabled, iniPath);
        IniWriteString(section, (p + L"TonemapCurve").c_str(),
            TonemapCurveToString(cc.tonemap.curve), iniPath);
        WritePrivateProfileFloat(section, (p + L"TonemapSourcePeak").c_str(), cc.tonemap.sourcePeakNits, iniPath);
        WritePrivateProfileFloat(section, (p + L"TonemapTargetPeak").c_str(), cc.tonemap.targetPeakNits, iniPath);
        WritePrivateProfileBool(section, (p + L"TonemapDynamic").c_str(), cc.tonemap.dynamicPeak, iniPath);
    }
    // FALD compensation layer: per mode (HDR_ and SDR_ — SDR runs it under Windows ACM).
    WritePrivateProfileBool(section, (p + L"FaldEnabled").c_str(), cc.fald.enabled, iniPath);
    IniWriteString(section, (p + L"FaldParamsPath").c_str(), cc.fald.paramsPath.c_str(), iniPath);
    WritePrivateProfileBool(section, (p + L"FaldPerChannelPedestal").c_str(), cc.fald.pedMode == 1, iniPath);
    // LED lag: mode 0 (off) / 3 (the panel clock, work guide C13) with its closure per tick + tick parity (-1 unknown / 0 / 1)
    IniWriteString(section, (p + L"FaldTemporalMode").c_str(), std::to_wstring(FaldTemporalModeOf(cc.fald.temporalMode)).c_str(), iniPath);
    WritePrivateProfileFloat(section, (p + L"FaldTemporalClosure").c_str(), cc.fald.clockClosure, iniPath);
    IniWriteString(section, (p + L"FaldTemporalParity").c_str(),
                   std::to_wstring(FaldPanelClockParity(cc.fald.clockParity)).c_str(), iniPath);
    // starfield balancing (experimental, default off; work guide S1): the GUI row's values + the INI/pipe-only ones
    const FaldStarfieldSettings& st = cc.fald.star;
    WritePrivateProfileBool(section, (p + L"FaldStarfield").c_str(), st.enabled, iniPath);
    // STAR TUNING: 1 = AUTO, 0 = CUSTOM. The five numbers AUTO governs are saved as stored, never as resolved: an older
    // build reads its own numbers back, and CUSTOM finds the user's.
    IniWriteString(section, (p + L"FaldStarAuto").c_str(), st.autoTune ? L"1" : L"0", iniPath);
    WritePrivateProfileFloat(section, (p + L"FaldStarEven").c_str(), st.even, iniPath);
    WritePrivateProfileFloat(section, (p + L"FaldStarTargetGain").c_str(), st.targetGain, iniPath);
    WritePrivateProfileFloat(section, (p + L"FaldStarTargetSigma").c_str(), st.targetSigma, iniPath);
    WritePrivateProfileFloat(section, (p + L"FaldStarKeepNits").c_str(), st.keepNits, iniPath);
    IniWriteString(section, (p + L"FaldStarEvenReach").c_str(), std::to_wstring(st.evenReach).c_str(), iniPath);
    WritePrivateProfileFloat(section, (p + L"FaldStarCapNits").c_str(), st.capNits, iniPath);
    WritePrivateProfileFloat(section, (p + L"FaldStarStrength").c_str(), st.strength, iniPath);
    WritePrivateProfileFloat(section, (p + L"FaldStarAreaLo").c_str(), st.areaLo, iniPath);
    WritePrivateProfileFloat(section, (p + L"FaldStarAreaHi").c_str(), st.areaHi, iniPath);
    WritePrivateProfileFloat(section, (p + L"FaldStarPeakHi").c_str(), st.peakHi, iniPath);
    IniWriteString(section, (p + L"FaldStarReach").c_str(), std::to_wstring(st.reach).c_str(), iniPath);
    WritePrivateProfileFloat(section, (p + L"FaldStarNbLo").c_str(), st.nbLo, iniPath);
    WritePrivateProfileFloat(section, (p + L"FaldStarNbHi").c_str(), st.nbHi, iniPath);
    // keys of removed FALD features, deleted so a saved file carries no dead switch (an old file loads without them):
    // LED lag modes 1 / 2's time constants and delay, the flank fade, its reserved item L, the core's A/B test mode
    // (2026-11-12)
    for (const wchar_t* k : { L"FaldTauRiseMs", L"FaldTauFallMs", L"FaldDelayFrames", L"FaldFlankFade", L"FaldLowExt",
                              L"FaldCoreModeTest" })
        IniWriteString(section, (p + k).c_str(), nullptr, iniPath);
    // the glow fill's keys (work guide S2, removed 2026-10-07): deleted, so a saved file carries no dead switch
    for (const wchar_t* k : { L"FaldGlowFill", L"FaldGlowStrength", L"FaldGlowReach", L"FaldGlowCapNits" })
        IniWriteString(section, (p + k).c_str(), nullptr, iniPath);
    // the starfield's lift (retired 2026-10-26: it raised the haze it was meant to even and lit 1-px UI lines): an old
    // value is never read, and the key is deleted so a saved file carries no dead setting
    IniWriteString(section, (p + L"FaldStarLift").c_str(), nullptr, iniPath);
}

void LoadColorCorrectionSettings(const wchar_t* section, const wchar_t* prefix,
                                  ColorCorrectionSettings& cc, const wchar_t* iniPath) {
    std::wstring p(prefix);
    // Primaries, grayscale, white balance, and desktop gamma are now in MHC settings.
    // Only tonemapping remains as a shader-level correction.
    bool isHDR = (p.find(L"HDR") != std::wstring::npos);
    if (isHDR) {
        cc.tonemap.enabled = GetPrivateProfileBool(section, (p + L"TonemapEnabled").c_str(), false, iniPath);
        wchar_t curveBuf[32] = {};
        IniGetStringW(section, (p + L"TonemapCurve").c_str(), L"BT2390", curveBuf, 32, iniPath);
        cc.tonemap.curve = StringToTonemapCurve(curveBuf);
        float srcPeak = GetPrivateProfileFloat(section, (p + L"TonemapSourcePeak").c_str(), 1000.0f, iniPath);
        float tgtPeak = GetPrivateProfileFloat(section, (p + L"TonemapTargetPeak").c_str(), 1000.0f, iniPath);
        cc.tonemap.sourcePeakNits = (srcPeak >= 10.0f && srcPeak <= 10000.0f) ? srcPeak : 1000.0f;
        cc.tonemap.targetPeakNits = (tgtPeak >= 10.0f && tgtPeak <= 10000.0f) ? tgtPeak : 1000.0f;
        cc.tonemap.dynamicPeak = GetPrivateProfileBool(section, (p + L"TonemapDynamic").c_str(), false, iniPath);
    }
    // FALD compensation layer: per mode (HDR_ and SDR_).
    cc.fald.enabled = GetPrivateProfileBool(section, (p + L"FaldEnabled").c_str(), false, iniPath);
    wchar_t faldBuf[1024] = {};
    IniGetStringW(section, (p + L"FaldParamsPath").c_str(), L"", faldBuf, 1024, iniPath);
    cc.fald.paramsPath = faldBuf;
    cc.fald.pedMode = GetPrivateProfileBool(section, (p + L"FaldPerChannelPedestal").c_str(), false, iniPath) ? 1u : 0u;
    {
        // LED lag: 3 = the panel clock; anything else is OFF — 1 / 2 (the first-order filter, removed 2026-11-12) included:
        // that filter was rejected as the panel's law, and the panel clock is a different, panel-specific law the user
        // did not choose. FaldTauRiseMs / FaldTauFallMs / FaldDelayFrames (its parameters) are no longer read.
        const int tmode = (int)IniGetIntW(section, (p + L"FaldTemporalMode").c_str(), 0, iniPath);
        cc.fald.temporalMode = FaldTemporalModeOf(tmode < 0 ? 0u : (unsigned int)tmode);
        // panel clock (mode 3): closure clamped to 0.05..1 (NaN -> 0.72), parity -1 / 0 / 1 (anything else -> -1 = unknown).
        // Read as text: GetPrivateProfileInt does not promise negative numbers, and an empty / garbage value must not
        // parse to 0 (a KNOWN parity).
        cc.fald.clockClosure = FaldPanelClockClosure(GetPrivateProfileFloat(section, (p + L"FaldTemporalClosure").c_str(), FALD_CLOCK_CLOSURE_DEFAULT, iniPath));
        wchar_t parityBuf[16] = {};
        IniGetStringW(section, (p + L"FaldTemporalParity").c_str(), L"-1", parityBuf, 16, iniPath);
        cc.fald.clockParity = FaldPanelClockParityFromText(parityBuf);
    }
    {
        // starfield balancing: absent keys = the defaults (off); every value is clamped to its range (FaldStarfieldClamp)
        FaldStarfieldSettings st;   // defaults = DLC StarfieldParams
        st.enabled = GetPrivateProfileBool(section, (p + L"FaldStarfield").c_str(), false, iniPath);
        st.even = GetPrivateProfileFloat(section, (p + L"FaldStarEven").c_str(), st.even, iniPath);
        st.targetGain = GetPrivateProfileFloat(section, (p + L"FaldStarTargetGain").c_str(), st.targetGain, iniPath);
        st.targetSigma = GetPrivateProfileFloat(section, (p + L"FaldStarTargetSigma").c_str(), st.targetSigma, iniPath);
        st.keepNits = GetPrivateProfileFloat(section, (p + L"FaldStarKeepNits").c_str(), st.keepNits, iniPath);
        int er = (int)IniGetIntW(section, (p + L"FaldStarEvenReach").c_str(), (int)st.evenReach, iniPath);
        st.evenReach = er < 0 ? 0u : (unsigned int)er;
        st.capNits = GetPrivateProfileFloat(section, (p + L"FaldStarCapNits").c_str(), st.capNits, iniPath);
        st.strength = GetPrivateProfileFloat(section, (p + L"FaldStarStrength").c_str(), st.strength, iniPath);
        st.areaLo = GetPrivateProfileFloat(section, (p + L"FaldStarAreaLo").c_str(), st.areaLo, iniPath);
        st.areaHi = GetPrivateProfileFloat(section, (p + L"FaldStarAreaHi").c_str(), st.areaHi, iniPath);
        st.peakHi = GetPrivateProfileFloat(section, (p + L"FaldStarPeakHi").c_str(), st.peakHi, iniPath);
        int rc = (int)IniGetIntW(section, (p + L"FaldStarReach").c_str(), (int)st.reach, iniPath);
        st.reach = rc < 0 ? 0u : (unsigned int)rc;
        st.nbLo = GetPrivateProfileFloat(section, (p + L"FaldStarNbLo").c_str(), st.nbLo, iniPath);
        st.nbHi = GetPrivateProfileFloat(section, (p + L"FaldStarNbHi").c_str(), st.nbHi, iniPath);
        FaldStarfieldClamp(st);
        // STAR TUNING: an INI without the key (older than AUTO) takes AUTO only when it never moved one of the five numbers
        // AUTO governs; anything the user changed stays in effect, as CUSTOM.
        st.autoTune = GetPrivateProfileBool(section, (p + L"FaldStarAuto").c_str(),
                                            FaldStarIsV1Defaults(st.keepNits, st.evenReach, st.areaLo, st.areaHi, st.reach),
                                            iniPath);
        cc.fald.star = st;
    }
    // (<mode>_FaldFlankFade, <mode>_FaldLowExt and <mode>_FaldCoreModeTest are no longer read: the flank fade and item L
    // are gone, the core is KC5 — FaldSettings' default — whatever an old file says; SaveColorCorrectionSettings deletes them)
}

void SaveMHCSettings(const wchar_t* section, const wchar_t* prefix,
                      const MHCSettings& mhc, const wchar_t* iniPath) {
    std::wstring p(prefix);
    WritePrivateProfileBool(section, (p + L"MHCEnabled").c_str(), mhc.enabled, iniPath);
    IniWriteString(section, (p + L"MHCProfilePath").c_str(), mhc.profilePath.c_str(), iniPath);
    IniWriteString(section, (p + L"MHCSourceFile").c_str(), mhc.sourceFilePath.c_str(), iniPath);
    WritePrivateProfileBool(section, (p + L"MHCSourceIs1DCube").c_str(), mhc.sourceIs1DCube, iniPath);
    WritePrivateProfileBool(section, (p + L"MHCPerChannelTRC").c_str(), mhc.hasPerChannelTRC, iniPath);

    // MHC's own primaries settings
    WritePrivateProfileBool(section, (p + L"MHCPrimariesEnabled").c_str(), mhc.primariesEnabled, iniPath);
    wchar_t presetBuf[8];
    swprintf_s(presetBuf, L"%d", mhc.primariesPreset);
    IniWriteString(section, (p + L"MHCPrimariesPreset").c_str(), presetBuf, iniPath);
    WritePrivateProfileXY(section, (p + L"MHCPrimariesRed").c_str(),
        mhc.customPrimaries.Rx, mhc.customPrimaries.Ry, iniPath);
    WritePrivateProfileXY(section, (p + L"MHCPrimariesGreen").c_str(),
        mhc.customPrimaries.Gx, mhc.customPrimaries.Gy, iniPath);
    WritePrivateProfileXY(section, (p + L"MHCPrimariesBlue").c_str(),
        mhc.customPrimaries.Bx, mhc.customPrimaries.By, iniPath);
    WritePrivateProfileXY(section, (p + L"MHCPrimariesWhite").c_str(),
        mhc.customPrimaries.Wx, mhc.customPrimaries.Wy, iniPath);

    // MHC's own grayscale settings
    WritePrivateProfileBool(section, (p + L"MHCGrayscaleEnabled").c_str(), mhc.baseGrayscale.enabled, iniPath);
    wchar_t pointsBuf[8];
    swprintf_s(pointsBuf, L"%d", mhc.baseGrayscale.pointCount);
    IniWriteString(section, (p + L"MHCGrayscalePoints").c_str(), pointsBuf, iniPath);

    IniWriteString(section, (p + L"MHCGrayscaleData").c_str(), JoinIniFloats(mhc.baseGrayscale.points).c_str(), iniPath);

    // Save per-channel RGB deviations for MHC grayscale
    {
        const wchar_t* devSuffix[] = { L"MHCGrayscaleDevR", L"MHCGrayscaleDevG", L"MHCGrayscaleDevB" };
        for (int ch = 0; ch < 3; ch++) {
            const auto& dev = mhc.baseGrayscale.rgbDeviations[ch];
            if (!dev.empty()) IniWriteString(section, (p + devSuffix[ch]).c_str(), JoinIniFloats(dev).c_str(), iniPath);
        }
    }

    bool isHDR = (p.find(L"HDR") != std::wstring::npos);
    if (isHDR) {
        WritePrivateProfileFloat(section, (p + L"MHCGrayscalePeak").c_str(), mhc.baseGrayscale.peakNits, iniPath);
    } else {
        WritePrivateProfileBool(section, (p + L"MHCGrayscale24").c_str(), mhc.baseGrayscale.use24Gamma, iniPath);
    }

    // White balance settings
    WritePrivateProfileBool(section, (p + L"MHCWhiteBalanceEnabled").c_str(), mhc.whiteBalanceEnabled, iniPath);
    WritePrivateProfileFloat(section, (p + L"MHCWhiteBalanceWx").c_str(), mhc.whiteBalanceWx, iniPath);
    WritePrivateProfileFloat(section, (p + L"MHCWhiteBalanceWy").c_str(), mhc.whiteBalanceWy, iniPath);

    // Stage bypasses (the interface's per-stage switches)
    WritePrivateProfileBool(section, (p + L"MHCBypassPrimaries").c_str(), mhc.bypassPrimaries, iniPath);
    WritePrivateProfileBool(section, (p + L"MHCBypassGrayscale").c_str(), mhc.bypassGrayscale, iniPath);

    // Desktop gamma (HDR only) + the SDR white level the installed profile's DG was baked with
    if (isHDR) {
        WritePrivateProfileBool(section, (p + L"MHCDesktopGamma").c_str(), mhc.desktopGammaEnabled, iniPath);
        WritePrivateProfileFloat(section, (p + L"MHCDgSdrWhiteNits").c_str(), mhc.dgSdrWhiteNits, iniPath);
    }

    // Permutation profile cache
    {
        wchar_t permBuf[8];
        swprintf_s(permBuf, L"%d", (int)mhc.activePerm);
        IniWriteString(section, (p + L"MHCActivePerm").c_str(), permBuf, iniPath);
        // The matrix maths revision the cached profiles were baked with; a re-bake still owed keeps the
        // revision the file carried on disk so it is not lost to a save before it happens.
        swprintf_s(permBuf, L"%d", mhc.matrixRebakePending ? mhc.matrixRevOnDisk : kMhcMatrixRev);
        IniWriteString(section, (p + L"MHCMatrixRev").c_str(), permBuf, iniPath);
    }
    for (int k = 0; k < MHCSettings::PERM_COUNT; k++) {
        std::wstring key = p + L"MHCPermPath" + std::to_wstring(k);
        // The bypass variants (k >= 8) are written only while cached, so an INI that never used a stage
        // switch keeps the eight entries it always had.
        const bool keep = k < 8 || !mhc.permPaths[k].empty();
        IniWriteString(section, key.c_str(), keep ? mhc.permPaths[k].c_str() : nullptr, iniPath);
        // HDR: the SDR white each cached variant's desktop gamma was baked with (0 = no DG in that bake)
        if (isHDR) {
            const std::wstring stampKey = p + L"MHCPermDgWhite" + std::to_wstring(k);
            if (keep) WritePrivateProfileFloat(section, stampKey.c_str(), mhc.permDgWhiteNits[k], iniPath);
            else IniWriteString(section, stampKey.c_str(), nullptr, iniPath);
            // ...and the refresh trim it was baked with: only while it carries one (an untrimmed cache, every cache
            // before the trim existed, writes nothing here).
            const std::wstring trimKey = p + L"MHCPermTrim" + std::to_wstring(k);
            const std::string& trim = mhc.permTrimStamp[k];
            const std::wstring trimW(trim.begin(), trim.end());
            IniWriteString(section, trimKey.c_str(), (keep && !mhc.permPaths[k].empty() && !trim.empty()) ? trimW.c_str()
                                                                                                         : nullptr,
                           iniPath);
        }
    }
    // The refresh-trim switch (HDR): written only when on — absent = off (the default since 3.0).
    if (isHDR) IniWriteString(section, (p + L"MHCRefreshTrim").c_str(), mhc.refreshTrimEnabled ? L"1" : nullptr, iniPath);
    // The one-step desktop gamma's record (HDR): the peak Windows reported before it, and the user's own default profile
    // it replaced. Written only when known: an INI that never used it keeps the keys it had.
    if (isHDR) {
        if (mhc.panelPeakNits > 0.0f) WritePrivateProfileFloat(section, (p + L"MHCPanelPeak").c_str(), mhc.panelPeakNits, iniPath);
        else IniWriteString(section, (p + L"MHCPanelPeak").c_str(), nullptr, iniPath);
        IniWriteString(section, (p + L"MHCPriorDefault").c_str(),
                       mhc.priorDefaultProfile.empty() ? nullptr : mhc.priorDefaultProfile.c_str(), iniPath);
    }

    // Correction grayscale (fine-tuning on top of base)
    WritePrivateProfileBool(section, (p + L"MHCCorrGSEnabled").c_str(), mhc.correctionGrayscale.enabled, iniPath);
    {
        wchar_t ptsBuf[8];
        swprintf_s(ptsBuf, L"%d", mhc.correctionGrayscale.pointCount);
        IniWriteString(section, (p + L"MHCCorrGSPoints").c_str(), ptsBuf, iniPath);
    }
    IniWriteString(section, (p + L"MHCCorrGSData").c_str(), JoinIniFloats(mhc.correctionGrayscale.points).c_str(), iniPath);
    {
        const wchar_t* devSuffix[] = { L"MHCCorrGSDevR", L"MHCCorrGSDevG", L"MHCCorrGSDevB" };
        for (int ch = 0; ch < 3; ch++) {
            const auto& dev = mhc.correctionGrayscale.rgbDeviations[ch];
            if (!dev.empty()) IniWriteString(section, (p + devSuffix[ch]).c_str(), JoinIniFloats(dev).c_str(), iniPath);
        }
    }
    if (isHDR) {
        WritePrivateProfileFloat(section, (p + L"MHCCorrGSPeak").c_str(), mhc.correctionGrayscale.peakNits, iniPath);
    } else {
        WritePrivateProfileBool(section, (p + L"MHCCorrGS24").c_str(), mhc.correctionGrayscale.use24Gamma, iniPath);
    }

    // Metadata for display labels
    IniWriteString(section, (p + L"MHCMetaPrimaries").c_str(), mhc.metaPrimaries.c_str(), iniPath);
    IniWriteString(section, (p + L"MHCMetaGamma").c_str(), mhc.metaGamma.c_str(), iniPath);
    IniWriteString(section, (p + L"MHCMetaWhiteBalance").c_str(), mhc.metaWhiteBalance.c_str(), iniPath);
    if (isHDR) {
        WritePrivateProfileFloat(section, (p + L"MHCMetaPeakNits").c_str(), mhc.metaPeakNits, iniPath);
    }
}

// A ';'-separated float list; an entry that is not entirely a number becomes NaN, so the shared
// validity rules (grayscale_validate.h) reject the whole list instead of reading it as 0.
static std::vector<float> ReadFloatListKey(const wchar_t* section, const std::wstring& key, const wchar_t* iniPath) {
    std::vector<float> out;
    wchar_t buf[1024] = {};
    IniGetStringW(section, key.c_str(), L"", buf, 1024, iniPath);
    if (buf[0] == L'\0') return out;
    wchar_t* ctx = nullptr;
    for (wchar_t* token = wcstok_s(buf, L";", &ctx); token; token = wcstok_s(nullptr, L";", &ctx)) {
        while (*token == L' ' || *token == L'\t') token++;
        wchar_t* end = nullptr;
        double v = _wcstod_l(token, &end, GetCLocale());
        while (end && (*end == L' ' || *end == L'\t')) end++;
        out.push_back((end == token || !end || *end != L'\0') ? std::nanf("") : (float)v);
    }
    return out;
}

int RestoreLegacyIdentityPoints(GrayscaleSettings& gs, bool isHDR) {
    // Builds before 3.0 wrote every point at 4 decimals, so an untouched (identity) point came back slightly off
    // its grid value: SDR point 1 of 32 (1/31)^2 = 0.0010406 as 0.0010 (-3.9 %), HDR 1/31 = 0.032258 as 0.0323
    // (+0.13 %). The editor showed those as edits nobody made and the bake used them. A point that reads back as
    // exactly the 4-decimal spelling of its identity value is that identity point (a deliberate level there is
    // below what the old format could store anyway).
    GrayscaleSettings identity;
    identity.pointCount = gs.pointCount;
    InitIdentityGrayscale(identity, isHDR);
    int restored = 0;
    for (size_t i = 0; i < gs.points.size() && i < identity.points.size(); i++) {
        const float exact = identity.points[i];
        if (gs.points[i] == exact) continue;
        wchar_t buf[32];
        _swprintf_s_l(buf, _countof(buf), L"%.4f", GetCLocale(), exact);
        if (gs.points[i] == (float)_wcstod_l(buf, nullptr, GetCLocale())) {
            gs.points[i] = exact;
            restored++;
        }
    }
    return restored;
}

// Whether this section's floats were written exactly (FormatIniFloat). A pre-identity [Monitor<N>] section only ever
// comes from an older build (this one marks it Migrated and never writes it again), whatever the file's version says;
// every other section is rewritten by each save, so the file's IniVersion — written last, and only by a save whose
// writes all landed — speaks for it.
static bool WrittenWithExactFloats(const wchar_t* section, const wchar_t* iniPath) {
    const size_t n = wcslen(kLegacySectionPrefix);
    if (_wcsnicmp(section, kLegacySectionPrefix, n) == 0 && iswdigit(section[n])) return false;
    return IniGetIntW(L"General", L"IniVersion", 0, iniPath) >= kIniVersionExactFloats;
}

// One grayscale slot: count (10/20/32, else 20), points, three per-channel gain lists. Whatever
// fails the shared rules is reset — the points to the slot's identity curve, a channel's gains to
// 1 — with a log line, and never reaches the MHC LUT bake. Base and correction slots alike.
static void LoadGrayscaleBlock(const wchar_t* section, const std::wstring& countKey, const std::wstring& dataKey,
                               const std::wstring (&devKeys)[3], GrayscaleSettings& gs, bool isHDR,
                               const wchar_t* iniPath) {
    const int n = IniGetIntW(section, countKey.c_str(), 20, iniPath);
    gs.pointCount = IsValidGrayscalePointCount(n) ? n : 20;
    gs.points = ReadFloatListKey(section, dataKey, iniPath);
    if (!GrayscalePointsValid(gs.points, gs.pointCount)) {
        if (!gs.points.empty()) {
            std::wcerr << L"Warning: " << section << L"/" << dataKey
                       << L" invalid (count/NaN/range), reinitializing to the identity curve" << std::endl;
        }
        InitIdentityGrayscale(gs, isHDR);
    } else if (!WrittenWithExactFloats(section, iniPath) && RestoreLegacyIdentityPoints(gs, isHDR) > 0) {
        // Only what an older build wrote: from this build on a point at such a spelling is a level the user set.
        std::wcout << L"Settings: " << section << L"/" << dataKey
                   << L": neutral points an older build rounded to 4 decimals restored to the exact identity" << std::endl;
    }
    for (int ch = 0; ch < 3; ch++) {
        std::vector<float> gains = ReadFloatListKey(section, devKeys[ch], iniPath);
        if (!GrayscaleGainsValid(gains, gs.pointCount)) {
            if (!gains.empty()) {
                std::wcerr << L"Warning: " << section << L"/" << devKeys[ch]
                           << L" invalid (count/NaN/range), reset to 1" << std::endl;
            }
            gains.assign(gs.pointCount, 1.0f);
        }
        gs.rgbDeviations[ch] = std::move(gains);
    }
}

void LoadMHCSettings(const wchar_t* section, const wchar_t* prefix,
                      MHCSettings& mhc, const wchar_t* iniPath) {
    std::wstring p(prefix);
    mhc.enabled = GetPrivateProfileBool(section, (p + L"MHCEnabled").c_str(), false, iniPath);

    wchar_t mhcPath[MAX_PATH] = {};
    IniGetStringW(section, (p + L"MHCProfilePath").c_str(), L"", mhcPath, MAX_PATH, iniPath);
    mhc.profilePath = mhcPath;
    // Extract filename
    std::wstring name = mhc.profilePath;
    size_t slash = name.find_last_of(L"\\/");
    if (slash != std::wstring::npos) name = name.substr(slash + 1);
    mhc.profileName = name;

    wchar_t srcFile[MAX_PATH] = {};
    IniGetStringW(section, (p + L"MHCSourceFile").c_str(), L"", srcFile, MAX_PATH, iniPath);
    mhc.sourceFilePath = srcFile;
    mhc.sourceIs1DCube = GetPrivateProfileBool(section, (p + L"MHCSourceIs1DCube").c_str(), false, iniPath);
    mhc.hasPerChannelTRC = GetPrivateProfileBool(section, (p + L"MHCPerChannelTRC").c_str(), false, iniPath);

    // MHC's own primaries
    mhc.primariesEnabled = GetPrivateProfileBool(section, (p + L"MHCPrimariesEnabled").c_str(), false, iniPath);
    int preset = IniGetIntW(section, (p + L"MHCPrimariesPreset").c_str(), 0, iniPath);
    mhc.primariesPreset = (preset >= 0 && preset < g_numPresetPrimaries) ? preset : 0;

    if (!GetPrivateProfileXY(section, (p + L"MHCPrimariesRed").c_str(),
            mhc.customPrimaries.Rx, mhc.customPrimaries.Ry, iniPath)) {
        mhc.customPrimaries.Rx = 0.6400f; mhc.customPrimaries.Ry = 0.3300f;
    }
    if (!GetPrivateProfileXY(section, (p + L"MHCPrimariesGreen").c_str(),
            mhc.customPrimaries.Gx, mhc.customPrimaries.Gy, iniPath)) {
        mhc.customPrimaries.Gx = 0.3000f; mhc.customPrimaries.Gy = 0.6000f;
    }
    if (!GetPrivateProfileXY(section, (p + L"MHCPrimariesBlue").c_str(),
            mhc.customPrimaries.Bx, mhc.customPrimaries.By, iniPath)) {
        mhc.customPrimaries.Bx = 0.1500f; mhc.customPrimaries.By = 0.0600f;
    }
    if (!GetPrivateProfileXY(section, (p + L"MHCPrimariesWhite").c_str(),
            mhc.customPrimaries.Wx, mhc.customPrimaries.Wy, iniPath)) {
        mhc.customPrimaries.Wx = 0.3127f; mhc.customPrimaries.Wy = 0.3290f;
    }

    // MHC's own grayscale
    bool isHDR = (p.find(L"HDR") != std::wstring::npos);
    mhc.baseGrayscale.enabled = GetPrivateProfileBool(section, (p + L"MHCGrayscaleEnabled").c_str(), false, iniPath);
    {
        const std::wstring devKeys[3] = { p + L"MHCGrayscaleDevR", p + L"MHCGrayscaleDevG", p + L"MHCGrayscaleDevB" };
        LoadGrayscaleBlock(section, p + L"MHCGrayscalePoints", p + L"MHCGrayscaleData", devKeys,
                           mhc.baseGrayscale, isHDR, iniPath);
    }

    if (isHDR) {
        float peakNits = GetPrivateProfileFloat(section, (p + L"MHCGrayscalePeak").c_str(), 10000.0f, iniPath);
        mhc.baseGrayscale.peakNits = (peakNits >= 10.0f && peakNits <= 10000.0f) ? peakNits : 10000.0f;
    } else {
        mhc.baseGrayscale.use24Gamma = GetPrivateProfileBool(section, (p + L"MHCGrayscale24").c_str(), false, iniPath);
    }

    // White balance settings
    mhc.whiteBalanceEnabled = GetPrivateProfileBool(section, (p + L"MHCWhiteBalanceEnabled").c_str(), false, iniPath);
    mhc.whiteBalanceWx = GetPrivateProfileFloat(section, (p + L"MHCWhiteBalanceWx").c_str(), 0.3127f, iniPath);
    mhc.whiteBalanceWy = GetPrivateProfileFloat(section, (p + L"MHCWhiteBalanceWy").c_str(), 0.3290f, iniPath);
    // Chromaticity coordinates must be finite and in (0,1); a corrupt INI value would
    // otherwise flow into the von Kries white-balance matrix.
    if (!std::isfinite(mhc.whiteBalanceWx) || mhc.whiteBalanceWx <= 0.0f || mhc.whiteBalanceWx >= 1.0f)
        mhc.whiteBalanceWx = 0.3127f;
    if (!std::isfinite(mhc.whiteBalanceWy) || mhc.whiteBalanceWy <= 0.0f || mhc.whiteBalanceWy >= 1.0f)
        mhc.whiteBalanceWy = 0.3290f;

    // Stage bypasses (absent = not bypassed)
    mhc.bypassPrimaries = GetPrivateProfileBool(section, (p + L"MHCBypassPrimaries").c_str(), false, iniPath);
    mhc.bypassGrayscale = GetPrivateProfileBool(section, (p + L"MHCBypassGrayscale").c_str(), false, iniPath);

    // Desktop gamma (HDR only). A missing reference white = a profile baked before it was tracked, i.e. at
    // the original fixed 80 nits; RefreshDesktopGammaSdrWhite re-bakes it once the live level differs.
    if (isHDR) {
        mhc.desktopGammaEnabled = GetPrivateProfileBool(section, (p + L"MHCDesktopGamma").c_str(), false, iniPath);
        float dgWhite = GetPrivateProfileFloat(section, (p + L"MHCDgSdrWhiteNits").c_str(), 80.0f, iniPath);
        mhc.dgSdrWhiteNits = IsValidSdrWhiteNits(dgWhite) ? dgWhite : 80.0f;
    }

    // Permutation profile cache
    int rawPerm = IniGetIntW(section, (p + L"MHCActivePerm").c_str(), 0, iniPath);
    mhc.activePerm = (rawPerm >= 0 && rawPerm < MHCSettings::PERM_COUNT) ? (uint8_t)rawPerm : 0;
    for (int k = 0; k < MHCSettings::PERM_COUNT; k++) {
        std::wstring key = p + L"MHCPermPath" + std::to_wstring(k);
        wchar_t permPath[MAX_PATH] = {};
        IniGetStringW(section, key.c_str(), L"", permPath, MAX_PATH, iniPath);
        mhc.permPaths[k] = permPath;
        // Extract filename from path
        std::wstring permName = mhc.permPaths[k];
        size_t permSlash = permName.find_last_of(L"\\/");
        if (permSlash != std::wstring::npos) permName = permName.substr(permSlash + 1);
        mhc.permNames[k] = permName;
        // HDR DG stamp. Absent = a cache saved before stamps existed: baked at the recorded level (loaded above;
        // 80 for those INIs). 0 = no DG in that bake; anything else unusable marks the entry stale (-1).
        mhc.permDgWhiteNits[k] = mhc.dgSdrWhiteNits;
        if (isHDR) {
            wchar_t stampBuf[32] = {};
            IniGetStringW(section, (p + L"MHCPermDgWhite" + std::to_wstring(k)).c_str(), L"",
                                     stampBuf, 32, iniPath);
            if (stampBuf[0] != L'\0') {
                wchar_t* end = nullptr;
                float stamp = (float)_wcstod_l(stampBuf, &end, GetCLocale());
                bool parsed = end && end != stampBuf;
                mhc.permDgWhiteNits[k] = (parsed && (stamp == 0.0f || IsValidSdrWhiteNits(stamp))) ? stamp : -1.0f;
            }
            // The refresh trim it was baked with. Absent = none (every cache before the trim existed). Anything but
            // a stamp's 16 hex digits marks the entry stale for every trim, "none" included (regenerated).
            wchar_t trimBuf[40] = {};
            IniGetStringW(section, (p + L"MHCPermTrim" + std::to_wstring(k)).c_str(), L"", trimBuf, 40,
                                     iniPath);
            mhc.permTrimStamp[k].clear();
            if (trimBuf[0] != L'\0') {
                bool hex = wcslen(trimBuf) == 16;
                for (const wchar_t* c = trimBuf; hex && *c; c++) hex = iswxdigit(*c) != 0;
                mhc.permTrimStamp[k] = "?";
                if (hex) {
                    std::string t;
                    for (const wchar_t* c = trimBuf; *c; c++) t += (char)towlower(*c);
                    mhc.permTrimStamp[k] = t;
                }
            }
        }
    }
    if (isHDR) mhc.refreshTrimEnabled = GetPrivateProfileBool(section, (p + L"MHCRefreshTrim").c_str(), false, iniPath);
    if (isHDR) {
        const float panel = GetPrivateProfileFloat(section, (p + L"MHCPanelPeak").c_str(), 0.0f, iniPath);
        mhc.panelPeakNits = (std::isfinite(panel) && panel > 0.0f && panel < kWindowsToneMapBypassNits) ? panel : 0.0f;
        wchar_t prior[MAX_PATH] = {};
        IniGetStringW(section, (p + L"MHCPriorDefault").c_str(), L"", prior, MAX_PATH, iniPath);
        mhc.priorDefaultProfile = prior;
    }
    // Backward compatibility: if no permutation data but old DG path exists, migrate
    if (mhc.permNames[mhc.activePerm].empty() && !mhc.profileName.empty()) {
        // Old format: profilePath is the active profile, compute perm from settings
        uint8_t perm = 0;
        if (mhc.whiteBalanceEnabled) {
            bool isD65 = (fabsf(mhc.whiteBalanceWx - 0.3127f) < 0.001f &&
                          fabsf(mhc.whiteBalanceWy - 0.3290f) < 0.001f);
            if (!isD65 && mhc.whiteBalanceWy > 0.001f) perm |= MHCSettings::PERM_WB;
        }
        if (isHDR && mhc.desktopGammaEnabled) perm |= MHCSettings::PERM_DG;
        if (mhc.correctionGrayscale.enabled) perm |= MHCSettings::PERM_GS;
        mhc.activePerm = perm;
        mhc.permNames[perm] = mhc.profileName;
        mhc.permPaths[perm] = mhc.profilePath;
        // Migrate old DG variant if present
        wchar_t dgPath[MAX_PATH] = {};
        IniGetStringW(section, (p + L"MHCProfilePathDG").c_str(), L"", dgPath, MAX_PATH, iniPath);
        if (dgPath[0] != L'\0') {
            uint8_t dgPerm = perm ^ MHCSettings::PERM_DG;  // opposite DG state
            std::wstring dgPathStr = dgPath;
            std::wstring dgName = dgPathStr;
            size_t dgSlash = dgName.find_last_of(L"\\/");
            if (dgSlash != std::wstring::npos) dgName = dgName.substr(dgSlash + 1);
            mhc.permNames[dgPerm] = dgName;
            mhc.permPaths[dgPerm] = dgPathStr;
        }
    }

    // Profiles baked before the white-balance matrix fixes (kMhcMatrixRev 2: SDR white-balance target kept
    // reachable, HDR gains solved in the native basis) differ only when white balance moves white. Forget
    // the cached variants (by name; the files go to the startup orphan cleanup) so each is re-baked on
    // demand, and re-bake the active one once — a swap between an old and a new variant would otherwise
    // change SDR brightness / the HDR white.
    //
    // Revision 3, HDR only: a profile stamped below it may predate the HDR matrix basis (2026-09-24: every
    // HDR matrix that is not the identity was emitted unconjugated, leaking red into green) and the HDR
    // curve's peak rule. Builds before revision 3 stamped such profiles "2" without re-baking them, and
    // which maths a given profile carries cannot be told from the settings — while a variant baked now (the
    // reported-peak, desktop-gamma and stage-bypass variants) uses the current maths. So every HDR profile
    // below revision 3 is re-baked once, whatever its matrix; one that was already current comes out with
    // the same bytes. Its cached variants are NOT forgotten here: the re-bake drops them when it succeeds
    // (ReplaceInstalledMhcProfile), and while it cannot run (the imported source file is missing) no new
    // variant can be baked either, so the old set stays whole and its swaps keep working.
    {
        const int rev = IniGetIntW(section, (p + L"MHCMatrixRev").c_str(), 1, iniPath);
        const bool wbMovesWhite = mhc.whiteBalanceEnabled &&
            !(fabsf(mhc.whiteBalanceWx - 0.3127f) < 0.001f && fabsf(mhc.whiteBalanceWy - 0.3290f) < 0.001f);
        if (rev < 2 && wbMovesWhite) {
            for (int k = 0; k < MHCSettings::PERM_COUNT; k++) {
                if (k == mhc.activePerm) continue;
                mhc.permNames[k].clear();
                mhc.permPaths[k].clear();
            }
            mhc.matrixRebakePending = (mhc.activePerm & MHCSettings::PERM_WB) && !mhc.profileName.empty();
        }
        if (rev < kMhcMatrixRev && isHDR && !mhc.profileName.empty()) mhc.matrixRebakePending = true;
        // What a save writes back while the re-bake is still owed: the stamp as it was.
        mhc.matrixRevOnDisk = rev < 1 ? 1 : (rev >= kMhcMatrixRev ? kMhcMatrixRev - 1 : rev);
    }

    // Correction grayscale (fine-tuning on top of base)
    mhc.correctionGrayscale.enabled = GetPrivateProfileBool(section, (p + L"MHCCorrGSEnabled").c_str(), false, iniPath);
    {
        // Same rules as the base slot (it used to check only the counts: a NaN or 1e9 point went
        // straight into the LUT bake).
        const std::wstring devKeys[3] = { p + L"MHCCorrGSDevR", p + L"MHCCorrGSDevG", p + L"MHCCorrGSDevB" };
        LoadGrayscaleBlock(section, p + L"MHCCorrGSPoints", p + L"MHCCorrGSData", devKeys,
                           mhc.correctionGrayscale, isHDR, iniPath);
    }

    if (isHDR) {
        float corrPeak = GetPrivateProfileFloat(section, (p + L"MHCCorrGSPeak").c_str(), 10000.0f, iniPath);
        mhc.correctionGrayscale.peakNits = (corrPeak >= 10.0f && corrPeak <= 10000.0f) ? corrPeak : 10000.0f;
    } else {
        mhc.correctionGrayscale.use24Gamma = GetPrivateProfileBool(section, (p + L"MHCCorrGS24").c_str(), false, iniPath);
    }

    // Metadata for display labels
    wchar_t metaBuf[256] = {};
    IniGetStringW(section, (p + L"MHCMetaPrimaries").c_str(), L"", metaBuf, 256, iniPath);
    mhc.metaPrimaries = metaBuf;
    IniGetStringW(section, (p + L"MHCMetaGamma").c_str(), L"", metaBuf, 256, iniPath);
    mhc.metaGamma = metaBuf;
    IniGetStringW(section, (p + L"MHCMetaWhiteBalance").c_str(), L"", metaBuf, 256, iniPath);
    mhc.metaWhiteBalance = metaBuf;
    if (isHDR) {
        mhc.metaPeakNits = GetPrivateProfileFloat(section, (p + L"MHCMetaPeakNits").c_str(), 0.0f, iniPath);
    }
}

// Whitelist separators: comma, semicolon, and line breaks (the editor is multi-line, so one exe per
// line is the natural way to type it). Not spaces: exe names can contain them.
static bool IsWhitelistSeparator(wchar_t c) { return c == L',' || c == L';' || c == L'\r' || c == L'\n'; }

std::wstring NormalizeWhitelistRaw(const std::wstring& raw) {
    std::wstring out, item;
    auto flush = [&]() {
        size_t start = item.find_first_not_of(L" \t");
        if (start != std::wstring::npos) {
            size_t end = item.find_last_not_of(L" \t");
            if (!out.empty()) out += L", ";
            out += item.substr(start, end - start + 1);
        }
        item.clear();
    };
    for (wchar_t c : raw) {
        if (IsWhitelistSeparator(c)) flush();
        else item += c;
    }
    flush();
    return out;
}

// Helper to parse comma-separated whitelist into vector of lowercase exe names
void ParseWhitelistString(const std::wstring& raw, std::vector<std::wstring>& out) {
    out.clear();
    if (raw.empty()) return;

    std::wstring item;
    for (wchar_t c : raw) {
        if (IsWhitelistSeparator(c)) {
            // Trim whitespace
            size_t start = item.find_first_not_of(L" \t");
            size_t end = item.find_last_not_of(L" \t");
            if (start != std::wstring::npos) {
                std::wstring trimmed = item.substr(start, end - start + 1);
                // Convert to lowercase
                for (wchar_t& ch : trimmed) {
                    ch = towlower(ch);
                }
                // Remove .exe extension if present (we'll match with and without)
                if (trimmed.size() > 4 && trimmed.substr(trimmed.size() - 4) == L".exe") {
                    trimmed = trimmed.substr(0, trimmed.size() - 4);
                }
                if (!trimmed.empty()) {
                    out.push_back(trimmed);
                }
            }
            item.clear();
        } else {
            item += c;
        }
    }
    // Handle last item
    size_t start = item.find_first_not_of(L" \t");
    size_t end = item.find_last_not_of(L" \t");
    if (start != std::wstring::npos) {
        std::wstring trimmed = item.substr(start, end - start + 1);
        for (wchar_t& ch : trimmed) {
            ch = towlower(ch);
        }
        if (trimmed.size() > 4 && trimmed.substr(trimmed.size() - 4) == L".exe") {
            trimmed = trimmed.substr(0, trimmed.size() - 4);
        }
        if (!trimmed.empty()) {
            out.push_back(trimmed);
        }
    }
}

// Parse comma-separated whitelist string into vector of lowercase exe names
void ParseGammaWhitelist() {
    std::lock_guard<std::mutex> lock(g_gammaWhitelistMutex);
    ParseWhitelistString(g_gammaWhitelistRaw, g_gammaWhitelist);
}

void ParseVrrWhitelist() {
    std::lock_guard<std::mutex> lock(g_vrrWhitelistMutex);
    ParseWhitelistString(g_vrrWhitelistRaw, g_vrrWhitelist);
}

// Read potentially long INI strings with expanding buffer (avoids truncation)
std::wstring g_uiDlcCharts;

static std::wstring ReadLongINIString(const wchar_t* section, const wchar_t* key, const wchar_t* path) {
    return IniReadValue(section, key, L"", path);
}

std::wstring EncodeIniText(const std::wstring& text) {
    bool plain = text.compare(0, 3, L"u8:") != 0 && (text.empty() || (text.front() != L' ' && text.back() != L' '));
    for (wchar_t c : text) if (c < 0x20 || c > 0x7E) { plain = false; break; }
    if (plain) return text;
    std::string utf8;
    if (!text.empty()) {
        const int n = WideCharToMultiByte(CP_UTF8, 0, text.data(), (int)text.size(), nullptr, 0, nullptr, nullptr);
        utf8.resize((size_t)(n > 0 ? n : 0));
        if (n > 0) WideCharToMultiByte(CP_UTF8, 0, text.data(), (int)text.size(), utf8.data(), n, nullptr, nullptr);
    }
    static const wchar_t* kHex = L"0123456789ABCDEF";
    std::wstring out = L"u8:";
    for (unsigned char b : utf8) {
        if (b > 0x20 && b < 0x7F && b != '%') {
            out += (wchar_t)b;
        } else {
            out += L'%';
            out += kHex[b >> 4];
            out += kHex[b & 15];
        }
    }
    return out;
}

std::wstring DecodeIniText(const std::wstring& stored) {
    if (stored.compare(0, 3, L"u8:") != 0) return stored;
    auto hex = [](wchar_t c) -> int {
        if (c >= L'0' && c <= L'9') return c - L'0';
        if (c >= L'A' && c <= L'F') return c - L'A' + 10;
        if (c >= L'a' && c <= L'f') return c - L'a' + 10;
        return -1;
    };
    std::string utf8;
    for (size_t i = 3; i < stored.size(); i++) {
        if (stored[i] == L'%') {
            if (i + 2 >= stored.size()) return stored;   // truncated escape
            const int hi = hex(stored[i + 1]), lo = hex(stored[i + 2]);
            if (hi < 0 || lo < 0) return stored;
            utf8 += (char)(hi * 16 + lo);
            i += 2;
        } else if (stored[i] > 0x7E) {
            return stored;   // not ours: leave it as written
        } else {
            utf8 += (char)stored[i];
        }
    }
    if (utf8.empty()) return std::wstring();
    const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), (int)utf8.size(), nullptr, 0);
    if (n <= 0) return stored;
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(), (int)utf8.size(), w.data(), n);
    return w;
}

// ============================================================================
// SECTION: Per-monitor sections (identity-keyed [Display<slot>] + legacy [Monitor<N>])
// ============================================================================

static std::vector<std::wstring> ListIniSections(const wchar_t* iniPath) {
    if (!iniPath) return {};
    IniReadCache* rc = t_iniReadCache;
    if (rc && _wcsicmp(rc->file.c_str(), iniPath) == 0) {
        return rc->doc.SectionNames();
    }
    ini_file::IniDocument doc;
    if (!doc.LoadFromFile(iniPath)) return {};
    return doc.SectionNames();
}

std::wstring TodayIsoDate() {
    SYSTEMTIME st = {};
    GetLocalTime(&st);
    wchar_t buf[16];
    swprintf_s(buf, L"%04u-%02u-%02u", (unsigned)st.wYear, (unsigned)st.wMonth, (unsigned)st.wDay);
    return buf;
}

std::vector<int> EnumerateSavedSectionIndices(const wchar_t* prefix, const wchar_t* iniPath) {
    std::vector<int> out;
    const std::wstring pre(prefix);
    for (const std::wstring& name : ListIniSections(iniPath)) {
        // Form "<prefix><digits>" — no sign, no whitespace, no other suffix. The prefix compare
        // is case-insensitive like the profile API itself: "[display3]" receives every write
        // addressed to "Display3", so it must also be loaded as slot 3.
        if (name.size() <= pre.size() || _wcsnicmp(name.c_str(), pre.c_str(), pre.size()) != 0) continue;
        std::wstring digits = name.substr(pre.size());
        bool allDigits = true;
        for (wchar_t c : digits) if (c < L'0' || c > L'9') { allDigits = false; break; }
        if (!allDigits || digits.size() > 6) continue;
        if (digits.size() > 1 && digits[0] == L'0') {
            // "Display007" is not the section the canonical name "Display7" addresses, so it
            // could be listed but never read back; leave the hand-edited section alone.
            std::wcout << L"Settings: ignoring non-canonical INI section [" << name << L"]" << std::endl;
            continue;
        }
        int idx = (int)wcstoul(digits.c_str(), nullptr, 10);
        if (idx >= (int)kMaxSavedMonitorSections) {
            std::wcout << L"Settings: ignoring out-of-range INI section [" << name << L"]" << std::endl;
            continue;
        }
        out.push_back(idx);
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
}

static std::wstring SectionName(const wchar_t* prefix, int n) {
    return std::wstring(prefix) + std::to_wstring(n);
}

void LoadMonitorSettings(const wchar_t* section, MonitorSettings& ms, const wchar_t* iniPath) {
    wchar_t sdrPath[MAX_PATH] = {};
    wchar_t hdrPath[MAX_PATH] = {};

    IniGetStringW(section, L"LUT_SDR", L"", sdrPath, MAX_PATH, iniPath);
    IniGetStringW(section, L"LUT_HDR", L"", hdrPath, MAX_PATH, iniPath);

    ms.sdrPath = sdrPath;
    ms.hdrPath = hdrPath;
    ms.sdrLutBypass = GetPrivateProfileBool(section, L"LUT_SDR_Bypass", false, iniPath);
    ms.hdrLutBypass = GetPrivateProfileBool(section, L"LUT_HDR_Bypass", false, iniPath);

    // Load color correction settings for both SDR and HDR
    LoadColorCorrectionSettings(section, L"SDR_", ms.sdrColorCorrection, iniPath);
    LoadColorCorrectionSettings(section, L"HDR_", ms.hdrColorCorrection, iniPath);

    // What Windows tells apps the HDR peak is (windows_tonemap.h). Before 3.0 it was a DisplayConfig override
    // (MaxTmlEnabled / MaxTmlPeak, applied at start): Auto replaces it — 10000 nits exactly while DesktopLUT tone maps,
    // what the override was for — except where it said 10000 with DesktopLUT's tone map off (the user tone maps
    // elsewhere and wanted Windows to stay out regardless): Bypass keeps that. A custom peak has no successor.
    wchar_t toneMapKey[16] = {};
    IniGetStringW(section, L"WindowsToneMap", L"", toneMapKey, 16, iniPath);
    if (toneMapKey[0]) {
        ms.windowsToneMap = ParseWindowsToneMap(toneMapKey);
    } else {
        const bool legacyOn = GetPrivateProfileBool(section, L"MaxTmlEnabled", false, iniPath);
        const float legacyPeak = GetPrivateProfileFloat(section, L"MaxTmlPeak", 1000.0f, iniPath);
        ms.windowsToneMap = legacyOn && legacyPeak >= kWindowsToneMapBypassNits && !ms.hdrColorCorrection.tonemap.enabled
                                ? WindowsToneMap::Bypass : WindowsToneMap::Auto;
    }

    // Load MHC settings (with own primaries and grayscale)
    LoadMHCSettings(section, L"SDR_", ms.sdrMHC, iniPath);
    LoadMHCSettings(section, L"HDR_", ms.hdrMHC, iniPath);
}

void SaveMonitorSettings(const wchar_t* section, const MonitorSettings& ms, const wchar_t* iniPath) {
    IniWriteString(section, L"LUT_SDR", ms.sdrPath.c_str(), iniPath);
    IniWriteString(section, L"LUT_HDR", ms.hdrPath.c_str(), iniPath);
    WritePrivateProfileBool(section, L"LUT_SDR_Bypass", ms.sdrLutBypass, iniPath);
    WritePrivateProfileBool(section, L"LUT_HDR_Bypass", ms.hdrLutBypass, iniPath);

    // Save color correction settings for both SDR and HDR
    SaveColorCorrectionSettings(section, L"SDR_", ms.sdrColorCorrection, iniPath);
    SaveColorCorrectionSettings(section, L"HDR_", ms.hdrColorCorrection, iniPath);

    // What Windows tells apps the HDR peak is; the pre-3.0 override keys it replaces go.
    IniWriteString(section, L"WindowsToneMap", WindowsToneMapKey(ms.windowsToneMap), iniPath);
    IniWriteString(section, L"MaxTmlEnabled", nullptr, iniPath);
    IniWriteString(section, L"MaxTmlPeak", nullptr, iniPath);

    // Save MHC settings (with own primaries and grayscale)
    SaveMHCSettings(section, L"SDR_", ms.sdrMHC, iniPath);
    SaveMHCSettings(section, L"HDR_", ms.hdrMHC, iniPath);
}

static void LoadIdentityKeys(const wchar_t* section, MonitorSettings& ms, const wchar_t* iniPath) {
    ms.identity.devicePath   = ReadLongINIString(section, L"DevicePath", iniPath);
    ms.identity.edidId       = ReadLongINIString(section, L"EdidId", iniPath);
    ms.identity.edidIdSerial = ReadLongINIString(section, L"EdidIdSerial", iniPath);
    ms.identity.friendlyName = ReadLongINIString(section, L"DisplayName", iniPath);
    ms.firstSeen             = ReadLongINIString(section, L"FirstSeen", iniPath);
    ms.lastSeen              = ReadLongINIString(section, L"LastSeen", iniPath);
    ms.label                 = DecodeIniText(ReadLongINIString(section, L"Label", iniPath));
}

static void SaveIdentityKeys(const wchar_t* section, const MonitorSettings& ms, const wchar_t* iniPath) {
    if (!ms.firstSeen.empty()) IniWriteString(section, L"FirstSeen", ms.firstSeen.c_str(), iniPath);
    if (!ms.lastSeen.empty())  IniWriteString(section, L"LastSeen", ms.lastSeen.c_str(), iniPath);
    IniWriteString(section, L"DisplayName", ms.identity.friendlyName.c_str(), iniPath);
    // The user's own name for the display; absent = the automatic one (the key is removed, not left empty).
    // Free text: escaped to ASCII (the INI stays in the system code page; DLC reads it as UTF-8).
    const std::wstring label = EncodeIniText(ms.label);
    IniWriteString(section, L"Label", label.empty() ? nullptr : label.c_str(), iniPath);
    IniWriteString(section, L"EdidId", ms.identity.edidId.c_str(), iniPath);
    // The EDID's ID serial number (bridges an EDID override, EdidIdsBridged); absent = not read yet.
    IniWriteString(section, L"EdidIdSerial", ms.identity.edidIdSerial.empty() ? nullptr : ms.identity.edidIdSerial.c_str(),
                   iniPath);
    // Written last of all the section's keys: a section with a DevicePath is a complete one.
    IniWriteString(section, L"DevicePath", ms.identity.devicePath.c_str(), iniPath);
}

void LoadMonitorSettingsPool(std::vector<MonitorSettings>& pool, const wchar_t* iniPath) {
    pool.clear();

    // Identity-keyed sections: one per display ever seen.
    for (int slot : EnumerateSavedSectionIndices(kDisplaySectionPrefix, iniPath)) {
        MonitorSettings ms;
        std::wstring section = SectionName(kDisplaySectionPrefix, slot);
        LoadMonitorSettings(section.c_str(), ms, iniPath);
        LoadIdentityKeys(section.c_str(), ms, iniPath);
        ms.slot = slot;
        if (ms.identity.empty()) {
            // Hand-edited, or a save cut short before its identity keys (written last): nothing
            // can ever match it, but it is the user's data — it stays parked with its slot
            // reserved, and the section on disk is left as is.
            std::wcout << L"Settings: [" << section << L"] has no display identity (kept, unmatched)" << std::endl;
        }
        pool.push_back(std::move(ms));
    }

    // Pre-identity sections: adopted by enumeration index the first time a display
    // shows up at that index, then marked Migrated=Display<slot> by SaveSettings (kept on
    // disk as the user's copy, never adopted again). Sections whose display is not
    // connected right now stay untouched until it is.
    for (int n : EnumerateSavedSectionIndices(kLegacySectionPrefix, iniPath)) {
        std::wstring section = SectionName(kLegacySectionPrefix, n);
        if (!ReadLongINIString(section.c_str(), L"Migrated", iniPath).empty()) continue;
        MonitorSettings ms;
        LoadMonitorSettings(section.c_str(), ms, iniPath);
        ms.legacyIndex = n;
        pool.push_back(std::move(ms));
    }
}

// Write every known display (live + parked). Payload first, identity keys last (the commit
// marker), then — for an entry just adopted from a legacy [Monitor<N>] section — the
// Migrated= mark on that section. Returns the slots whose legacy claim was retired, so the
// caller can clear legacyIndex on the in-memory entries.
static std::vector<int> SaveMonitorSettingsPool(const std::vector<MonitorSettings>& live,
                                                const std::vector<MonitorSettings>& parked,
                                                const wchar_t* iniPath) {
    std::vector<int> migratedSlots;
    auto saveOne = [&](const MonitorSettings& ms) {
        if (ms.identity.empty() || ms.slot < 0) {
            // Unclaimed legacy entry: its [Monitor<N>] section is still on disk, untouched.
            // Identity-less [Display<slot>] from disk: left exactly as it is.
            // Anonymous live entry (identity query never succeeded): nothing to key it by.
            if (ms.legacyIndex < 0 && ms.slot < 0) {
                std::wcout << L"Settings: skipping an unidentified display's settings (not persisted)"
                           << std::endl;
            }
            return;
        }
        std::wstring section = SectionName(kDisplaySectionPrefix, ms.slot);
        SaveMonitorSettings(section.c_str(), ms, iniPath);
        SaveIdentityKeys(section.c_str(), ms, iniPath);
        if (ms.legacyIndex >= 0) {
            // Migrated: mark (never delete) the pre-identity section so it is not adopted
            // twice, and the user's original copy survives a mis-adoption (another panel on
            // the old display's connector).
            std::wstring legacy = SectionName(kLegacySectionPrefix, ms.legacyIndex);
            IniWriteString(legacy.c_str(), L"Migrated", section.c_str(), iniPath);
            std::wcout << L"Settings: migrated [" << legacy << L"] -> [" << section << L"]" << std::endl;
            migratedSlots.push_back(ms.slot);
        }
    };
    for (const auto& ms : live) saveOne(ms);
    for (const auto& ms : parked) saveOne(ms);
    return migratedSlots;
}

namespace {

bool SaveSettingsImpl(const wchar_t* deleteSection) {
    std::wstring iniPath = GetIniPath();

    // One save/delete at a time (any thread): shares g_iniWriteMutex with DeleteIniSection and
    // unbatched IniWriteString so a concurrent delete/save can never clobber or resurrect sections.
    std::lock_guard<std::recursive_mutex> saveLock(g_iniWriteMutex);
    IniWriteBatch batch(iniPath);

    if (deleteSection && *deleteSection) {
        IniWriteString(deleteSection, nullptr, nullptr, iniPath.c_str());
    }

    // Save general settings
    // DesktopGamma is now per-monitor (MHCDesktopGamma in each monitor section) — not saved globally
    WritePrivateProfileBool(L"General", L"TetrahedralInterp", g_tetrahedralInterp.load(), iniPath.c_str());
    WritePrivateProfileBool(L"General", L"HdrDither", g_hdrDither.load(), iniPath.c_str());
    WritePrivateProfileBool(L"General", L"LogPeakDetection", g_logPeakDetection.load(), iniPath.c_str());
    WritePrivateProfileBool(L"General", L"ConsoleLog", g_consoleEnabled.load(), iniPath.c_str());
    WritePrivateProfileBool(L"General", L"ShowFrameTiming", g_showFrameTiming.load(), iniPath.c_str());
    WritePrivateProfileBool(L"General", L"ShowMotionBar", g_showMotionBar.load(), iniPath.c_str());
    WritePrivateProfileBool(L"General", L"FramePacerEnabled", g_framePacerEnabled.load(), iniPath.c_str());
    WritePrivateProfileBool(L"General", L"FramePacerSpinWait", g_framePacerSpinWait.load(), iniPath.c_str());
    WritePrivateProfileBool(L"General", L"FrameBuffer", g_frameBufferEnabled.load(), iniPath.c_str());
    WritePrivateProfileBool(L"General", L"FramePacerLog", g_framePacerLogEnabled.load(), iniPath.c_str());
    {
        wchar_t buf[32];
        swprintf_s(buf, L"%d", g_frameBufferIdleMs.load());
        IniWriteString(L"General", L"FrameBufferIdleMs", buf, iniPath.c_str());
    }
    WritePrivateProfileBool(L"General", L"DwmHookMode", g_dwmHookMode.load(), iniPath.c_str());
    WritePrivateProfileBool(L"General", L"DwmHookSelectiveIFlip", g_dwmHookSelectiveIFlip.load(), iniPath.c_str());
    WritePrivateProfileBool(L"General", L"DwmHookSelectiveMpo", g_dwmHookSelectiveMpo.load(), iniPath.c_str());
    WritePrivateProfileBool(L"General", L"DwmHookSdrGamma22", g_dwmHookSdrGamma22.load(), iniPath.c_str());
    WritePrivateProfileBool(L"General", L"DwmHookAcmWideResidual", g_dwmHookAcmWideResidual.load(), iniPath.c_str());
    WritePrivateProfileBool(L"General", L"DwmHookBt2390ChromaScale", g_dwmHookBt2390ChromaScale.load(), iniPath.c_str());
    WritePrivateProfileBool(L"General", L"HwLutSinkEnabled", g_hwLutSinkEnabled.load(), iniPath.c_str());
    WritePrivateProfileFloat(L"General", L"DwmHookDebandStrength", g_dwmHookDebandStrength.load(), iniPath.c_str());
    WritePrivateProfileFloat(L"General", L"DwmHookWarmthKelvin", g_dwmHookWarmthKelvin.load(), iniPath.c_str());
    {
        wchar_t abuf[32];
        swprintf_s(abuf, L"%d", g_dwmHookAnalysisMode.load());
        IniWriteString(L"General", L"DwmHookAnalysisMode", abuf, iniPath.c_str());
    }
    // CalibrationControl is intentionally per-session (never persisted armed across restarts).
    WritePrivateProfileBool(L"General", L"CalibrationControl", false, iniPath.c_str());
    // One line in the INI: a raw line break in the value would end it there (the rest of the list lost).
    IniWriteString(L"General", L"GammaWhitelist", NormalizeWhitelistRaw(g_gammaWhitelistRaw).c_str(), iniPath.c_str());
    WritePrivateProfileBool(L"General", L"VRRWhitelistEnabled", g_vrrWhitelistEnabled.load(), iniPath.c_str());
    IniWriteString(L"General", L"VRRWhitelist", NormalizeWhitelistRaw(g_vrrWhitelistRaw).c_str(), iniPath.c_str());
    IniWriteString(L"General", L"FaldFlankFadeForce", nullptr, iniPath.c_str());   // the removed flank fade's (2026-11-12)

    // Save hotkey settings
    WritePrivateProfileBool(L"General", L"HotkeyGammaEnabled", g_hotkeyGammaEnabled.load(), iniPath.c_str());
    WritePrivateProfileBool(L"General", L"HotkeyHdrEnabled", g_hotkeyHdrEnabled.load(), iniPath.c_str());
    WritePrivateProfileBool(L"General", L"HotkeyAnalysisEnabled", g_hotkeyAnalysisEnabled.load(), iniPath.c_str());
    wchar_t keyBuf[2] = { (wchar_t)g_hotkeyGammaKey, 0 };
    IniWriteString(L"General", L"HotkeyGammaKey", keyBuf, iniPath.c_str());
    keyBuf[0] = (wchar_t)g_hotkeyHdrKey;
    IniWriteString(L"General", L"HotkeyHdrKey", keyBuf, iniPath.c_str());
    keyBuf[0] = (wchar_t)g_hotkeyAnalysisKey;
    IniWriteString(L"General", L"HotkeyAnalysisKey", keyBuf, iniPath.c_str());
    WritePrivateProfileBool(L"General", L"HotkeyFaldEnabled", g_hotkeyFaldEnabled.load(), iniPath.c_str());
    keyBuf[0] = (wchar_t)g_hotkeyFaldKey;
    IniWriteString(L"General", L"HotkeyFaldKey", keyBuf, iniPath.c_str());

    // Save startup settings
    WritePrivateProfileBool(L"General", L"StartMinimized", g_startMinimized.load(), iniPath.c_str());

    // Interface. [UI] Interface (new / classic, 3.0.0) is gone with the classic window: deleted.
    IniWriteString(L"UI", L"Interface", nullptr, iniPath.c_str());
    IniWriteString(L"UI", L"DlcFolder", g_dlcFolder.empty() ? nullptr : g_dlcFolder.c_str(), iniPath.c_str());
    IniWriteString(L"UI", L"DlcFolderLast", g_dlcFolderLast.empty() ? nullptr : g_dlcFolderLast.c_str(), iniPath.c_str());
    IniWriteString(L"UI", L"RecalReminderDays", std::to_wstring(g_recalReminderDays).c_str(), iniPath.c_str());
    static const wchar_t* const kThemeKeys[] = { L"dark", L"gray", L"light" };
    IniWriteString(L"UI", L"Theme", kThemeKeys[g_uiTheme >= 0 && g_uiTheme <= 2 ? g_uiTheme : 0], iniPath.c_str());
    IniWriteString(L"UI", L"DlcCharts", g_uiDlcCharts.empty() ? nullptr : g_uiDlcCharts.c_str(), iniPath.c_str());

    // Save per-display settings: live displays and parked (currently disconnected) ones,
    // each under its identity-keyed [Display<slot>] section. Written from a snapshot taken
    // under g_monitorSettingsMutex: other threads assign profileName/activePerm (heap
    // strings) under it, and the INI writes are far too slow to hold the lock across.
    std::vector<MonitorSettings> live, parked;
    {
        const std::wstring today = TodayIsoDate();
        std::lock_guard<std::mutex> lock(g_monitorSettingsMutex);
        for (auto& ms : g_gui.monitorSettings) {
            if (!ms.identity.empty()) ms.lastSeen = today;   // connected right now
        }
        live = g_gui.monitorSettings;
        parked = g_gui.parkedSettings;
    }
    std::vector<int> migratedSlots = SaveMonitorSettingsPool(live, parked, iniPath.c_str());
    // The version is written into the same atomic batch: either the whole updated file lands in one atomic
    // MoveFileExW, or the previous DesktopLUT.ini stays intact on disk.
    if (!batch.AnyWriteFailed())
        IniWriteString(L"General", L"IniVersion", std::to_wstring(kIniVersion).c_str(), iniPath.c_str());
    const bool flushed = batch.Flush() && !batch.AnyWriteFailed();
    if (flushed && !migratedSlots.empty()) {
        // Only retire in-memory legacy claims AFTER Migrated=Display<slot> has committed to disk.
        std::lock_guard<std::mutex> lock(g_monitorSettingsMutex);
        for (auto* vec : { &g_gui.monitorSettings, &g_gui.parkedSettings }) {
            for (auto& ms : *vec) {
                if (ms.legacyIndex >= 0 &&
                    std::find(migratedSlots.begin(), migratedSlots.end(), ms.slot) != migratedSlots.end()) {
                    ms.legacyIndex = -1;
                }
            }
        }
    } else if (!flushed) {
        std::wcerr << L"Warning: Failed to flush DesktopLUT.ini (err=" << GetLastError() << L")" << std::endl;
    }
    ui::Invalidate();   // every settings change ends in a save: let the interface redraw (any thread)
    return flushed;
}

}  // namespace

void SaveSettings() {
    (void)SaveSettingsImpl(nullptr);
}

bool SaveSettingsDeletingSection(const wchar_t* section) {
    return SaveSettingsImpl(section);
}

bool DefaultDwmHookMode() {
    // RtlGetVersion: the real build number, whatever compatibility mode or manifest the process runs under.
    typedef LONG (WINAPI* RtlGetVersionFn)(OSVERSIONINFOW*);
    OSVERSIONINFOW v = {};
    v.dwOSVersionInfoSize = sizeof(v);
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    RtlGetVersionFn fn = ntdll ? (RtlGetVersionFn)GetProcAddress(ntdll, "RtlGetVersion") : nullptr;
    return fn && fn(&v) == 0 && v.dwBuildNumber >= 22000;
}

bool LoadSettings() {
    std::wstring iniPath = GetIniPath();
    IniReadBatch readBatch(iniPath);

    // Load general settings
    // DesktopGamma is now per-monitor (derived from MHCDesktopGamma after monitors load below)
    g_tetrahedralInterp.store(GetPrivateProfileBool(L"General", L"TetrahedralInterp", true, iniPath.c_str()));
    g_hdrDither.store(GetPrivateProfileBool(L"General", L"HdrDither", true, iniPath.c_str()));
    // The core layer's rate-cap governor forced off (fald.h g_faldCoreForce; REFERENCE.md): an INI-only key, read, never
    // written (absent = 0 = the governor decides). ([General] FaldFlankFadeForce, the removed flank fade's, is not read:
    // SaveSettings deletes it.)
    g_faldCoreForce.store(GetPrivateProfileBool(L"General", L"FaldCoreForce", false, iniPath.c_str()));
    g_logPeakDetection.store(GetPrivateProfileBool(L"General", L"LogPeakDetection", false, iniPath.c_str()));
    g_consoleEnabled.store(GetPrivateProfileBool(L"General", L"ConsoleLog", false, iniPath.c_str()));
    g_showFrameTiming.store(GetPrivateProfileBool(L"General", L"ShowFrameTiming", false, iniPath.c_str()));
    g_showMotionBar.store(GetPrivateProfileBool(L"General", L"ShowMotionBar", false, iniPath.c_str()));
    g_framePacerEnabled.store(GetPrivateProfileBool(L"General", L"FramePacerEnabled", true, iniPath.c_str()));
    g_framePacerSpinWait.store(GetPrivateProfileBool(L"General", L"FramePacerSpinWait", true, iniPath.c_str()));
    g_frameBufferEnabled.store(GetPrivateProfileBool(L"General", L"FrameBuffer", true, iniPath.c_str()));
    g_framePacerLogEnabled.store(GetPrivateProfileBool(L"General", L"FramePacerLog", false, iniPath.c_str()));
    int idleMs = (int)IniGetIntW(L"General", L"FrameBufferIdleMs", 3000, iniPath.c_str());
    if (idleMs < 0) idleMs = 0;
    if (idleMs > 3600000) idleMs = 3600000;
    g_frameBufferIdleMs.store(idleMs);
    g_dwmHookMode.store(GetPrivateProfileBool(L"General", L"DwmHookMode", DefaultDwmHookMode(), iniPath.c_str()));
    g_dwmHookSelectiveIFlip.store(GetPrivateProfileBool(L"General", L"DwmHookSelectiveIFlip", false, iniPath.c_str()));
    g_dwmHookSelectiveMpo.store(GetPrivateProfileBool(L"General", L"DwmHookSelectiveMpo", false, iniPath.c_str()));
    g_dwmHookSdrGamma22.store(GetPrivateProfileBool(L"General", L"DwmHookSdrGamma22", false, iniPath.c_str()));
    g_dwmHookAcmWideResidual.store(GetPrivateProfileBool(L"General", L"DwmHookAcmWideResidual", false, iniPath.c_str()));
    g_dwmHookBt2390ChromaScale.store(GetPrivateProfileBool(L"General", L"DwmHookBt2390ChromaScale", false, iniPath.c_str()));
    g_hwLutSinkEnabled.store(GetPrivateProfileBool(L"General", L"HwLutSinkEnabled", false, iniPath.c_str()));
    {
        float db = GetPrivateProfileFloat(L"General", L"DwmHookDebandStrength", 0.0f, iniPath.c_str());
        if (!std::isfinite(db) || db < 0.0f) db = 0.0f;
        if (db > 1.0f) db = 1.0f;
        g_dwmHookDebandStrength.store(db);

        float wk = GetPrivateProfileFloat(L"General", L"DwmHookWarmthKelvin", 6500.0f, iniPath.c_str());
        if (!std::isfinite(wk) || wk <= 0.0f) wk = 6500.0f;
        if (wk < 1900.0f) wk = 1900.0f;
        if (wk > 10000.0f) wk = 10000.0f;
        g_dwmHookWarmthKelvin.store(wk);

        int am = (int)IniGetIntW(L"General", L"DwmHookAnalysisMode", 0, iniPath.c_str());
        if (am < 0 || am > 3) am = 0;
        g_dwmHookAnalysisMode.store(am);
    }
    // CalibrationControl is per-session: always start disarmed (ignoring stale CalibrationControl=1 in older INIs).
    g_calibrationControlEnabled.store(false);

    // Load gamma whitelist (expanding buffer to avoid truncation)
    g_gammaWhitelistRaw = ReadLongINIString(L"General", L"GammaWhitelist", iniPath.c_str());
    ParseGammaWhitelist();

    // Load VRR whitelist
    g_vrrWhitelistEnabled.store(GetPrivateProfileBool(L"General", L"VRRWhitelistEnabled", false, iniPath.c_str()));
    g_vrrWhitelistRaw = ReadLongINIString(L"General", L"VRRWhitelist", iniPath.c_str());
    ParseVrrWhitelist();

    // Load hotkey settings
    g_hotkeyGammaEnabled.store(GetPrivateProfileBool(L"General", L"HotkeyGammaEnabled", true, iniPath.c_str()));
    g_hotkeyHdrEnabled.store(GetPrivateProfileBool(L"General", L"HotkeyHdrEnabled", true, iniPath.c_str()));
    g_hotkeyAnalysisEnabled.store(GetPrivateProfileBool(L"General", L"HotkeyAnalysisEnabled", true, iniPath.c_str()));
    wchar_t keyBuf[4] = {};
    IniGetStringW(L"General", L"HotkeyGammaKey", L"G", keyBuf, 4, iniPath.c_str());
    { wchar_t ch = towupper(keyBuf[0]); g_hotkeyGammaKey = (ch >= L'A' && ch <= L'Z') ? (char)ch : 'G'; }
    IniGetStringW(L"General", L"HotkeyHdrKey", L"Z", keyBuf, 4, iniPath.c_str());
    { wchar_t ch = towupper(keyBuf[0]); g_hotkeyHdrKey = (ch >= L'A' && ch <= L'Z') ? (char)ch : 'Z'; }
    IniGetStringW(L"General", L"HotkeyAnalysisKey", L"X", keyBuf, 4, iniPath.c_str());
    { wchar_t ch = towupper(keyBuf[0]); g_hotkeyAnalysisKey = (ch >= L'A' && ch <= L'Z') ? (char)ch : 'X'; }
    // The FALD A/B toggle: off when the key is absent (an INI from before it), so nobody gets a new global hotkey.
    g_hotkeyFaldEnabled.store(GetPrivateProfileBool(L"General", L"HotkeyFaldEnabled", false, iniPath.c_str()));
    IniGetStringW(L"General", L"HotkeyFaldKey", L"F", keyBuf, 4, iniPath.c_str());
    { wchar_t ch = towupper(keyBuf[0]); g_hotkeyFaldKey = (ch >= L'A' && ch <= L'Z') ? (char)ch : 'F'; }

    // Load startup settings
    g_startMinimized.store(GetPrivateProfileBool(L"General", L"StartMinimized", false, iniPath.c_str()));

    // The interface's own settings. ([UI] Interface, the 3.0.0 choice between this interface and the classic window, is
    // not read: the classic window is gone, and SaveSettings deletes the key.)
    {
        wchar_t buf[MAX_PATH] = {};
        g_dlcFolder = ReadLongINIString(L"UI", L"DlcFolder", iniPath.c_str());
        g_dlcFolderLast = ReadLongINIString(L"UI", L"DlcFolderLast", iniPath.c_str());
        const int days = (int)IniGetIntW(L"UI", L"RecalReminderDays", 90, iniPath.c_str());
        g_recalReminderDays = days >= 0 && days <= 3650 ? days : 90;
        buf[0] = 0;
        IniGetStringW(L"UI", L"Theme", L"dark", buf, MAX_PATH, iniPath.c_str());
        g_uiTheme = _wcsicmp(buf, L"gray") == 0 ? 1 : (_wcsicmp(buf, L"light") == 0 ? 2 : 0);   // unknown -> dark
        g_uiDlcCharts = ReadLongINIString(L"UI", L"DlcCharts", iniPath.c_str());
    }

    // Per-display settings: read every saved display into the parked pool, then attach
    // each live monitor's entry by identity. A display that is powered off right now
    // simply stays parked — its settings (and its MHC profile files) are held until it
    // returns, and they follow the panel if Windows enumerates it at another index.
    std::vector<MonitorSettings> pool;
    LoadMonitorSettingsPool(pool, iniPath.c_str());
    {
        std::lock_guard<std::mutex> lock(g_monitorSettingsMutex);
        g_gui.monitorSettings.clear();
        g_gui.parkedSettings = std::move(pool);
    }
    const bool allIdentified = ResolveMonitorSettings(g_gui.monitors).allIdentified;

    // Derive desktop gamma global from the live monitors' MHC settings.
    // DG is user intent — if desktopGammaEnabled is set, flag it active.
    // Processing init will auto-generate an identity MHC profile if needed.
    bool anyDG = false;
    {
        std::lock_guard<std::mutex> lock(g_monitorSettingsMutex);
        for (const auto& ms : g_gui.monitorSettings)
            if (ms.hdrMHC.desktopGammaEnabled) { anyDG = true; break; }
    }
    g_userDesktopGammaMode.store(anyDG);
    g_desktopGammaMode.store(anyDG);
    return allIdentified;
}

