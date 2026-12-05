// DesktopLUT - settings.h
// INI settings persistence

#pragma once

#include "types.h"
#include <string>

// Cached C locale for locale-independent float parsing/writing.
// _wtof and swprintf_s use the thread locale which may use comma as decimal
// separator on European systems, breaking float round-trips.
_locale_t GetCLocale();

// Get path to INI file (next to exe)
std::wstring GetIniPath();

// Helper to write float to INI
void WritePrivateProfileFloat(const wchar_t* section, const wchar_t* key, float value, const wchar_t* file);

// A float as INI text: "%.4f" (what every earlier build wrote) when that reads back as the same float, else the
// 9 significant digits that always do. Locale-independent.
std::wstring FormatIniFloat(float value);

// While one is alive on this thread, this file's INI writes (the settings writers above and SaveSettings) are
// buffered in memory and flushed ONCE atomically (temp file + FlushFileBuffers + MoveFileExW) when Flush() or
// ~IniWriteBatch() runs, and skipped entirely if nothing changed.
namespace settings_detail { struct IniWriteCache; struct IniReadCache; }
class IniWriteBatch {
public:
    explicit IniWriteBatch(const std::wstring& file);
    ~IniWriteBatch();
    IniWriteBatch(const IniWriteBatch&) = delete;
    IniWriteBatch& operator=(const IniWriteBatch&) = delete;
    // Flush dirty buffered writes to disk atomically right now. Returns true if clean or flushed cleanly.
    bool Flush();
    // A write or flush made inside this batch (or the outer one it joined) did not land.
    bool AnyWriteFailed() const;

private:
    settings_detail::IniWriteCache* m_cache = nullptr;
    settings_detail::IniWriteCache* m_prev = nullptr;
};
// While alive on this thread, reads of `file` reuse a single parsed IniDocument in memory (1 file read for LoadSettings).
class IniReadBatch {
public:
    explicit IniReadBatch(const std::wstring& file);
    ~IniReadBatch();
    IniReadBatch(const IniReadBatch&) = delete;
    IniReadBatch& operator=(const IniReadBatch&) = delete;

private:
    settings_detail::IniReadCache* m_cache = nullptr;
    settings_detail::IniReadCache* m_prev = nullptr;
};
// How many atomic disk writes this file's INI writers have issued so far.
// For tests: a batched save of unchanged settings must add none, and any changed save issues at most 1.
uint64_t IniWritesIssued();

// Delete an entire INI section (e.g. when forgetting a parked display).
bool DeleteIniSection(const wchar_t* section, const wchar_t* iniPath);

// Helper to read float from INI
float GetPrivateProfileFloat(const wchar_t* section, const wchar_t* key, float def, const wchar_t* file);

// Helper to read bool from INI (accepts "true"/"false", "1"/"0", "yes"/"no")
bool GetPrivateProfileBool(const wchar_t* section, const wchar_t* key, bool def, const wchar_t* file);

// Save color correction settings with a prefix (SDR_ or HDR_)
void SaveColorCorrectionSettings(const wchar_t* section, const wchar_t* prefix,
                                  const ColorCorrectionSettings& cc, const wchar_t* iniPath);

// Load color correction settings with a prefix (SDR_ or HDR_)
void LoadColorCorrectionSettings(const wchar_t* section, const wchar_t* prefix,
                                  ColorCorrectionSettings& cc, const wchar_t* iniPath);

// Save MHC settings with a prefix (SDR_ or HDR_)
void SaveMHCSettings(const wchar_t* section, const wchar_t* prefix,
                      const MHCSettings& mhc, const wchar_t* iniPath);

// Load MHC settings with a prefix (SDR_ or HDR_)
void LoadMHCSettings(const wchar_t* section, const wchar_t* prefix,
                      MHCSettings& mhc, const wchar_t* iniPath);

// A grayscale slot loaded from an INI an older build wrote (every point at 4 decimals): each point that is exactly
// the 4-decimal spelling of its identity value becomes the exact identity value. Returns how many changed.
// (Exposed for testing; the loader calls it for every slot.)
int RestoreLegacyIdentityPoints(GrayscaleSettings& gs, bool isHDR);

// Per-display sections. Settings are keyed by physical display identity:
//   [Display<slot>]  the per-monitor keys + DevicePath= / EdidId= / EdidIdSerial= / DisplayName= /
//                    FirstSeen= / LastSeen=. The identity keys are written LAST: they are
//                    the commit marker, so a section cut short by a crash carries no
//                    identity and can never shadow anything.
//   [Monitor<N>]     pre-identity format (enumeration index). Loaded as "legacy"
//                    entries, adopted by index the first time a display appears at
//                    that index, then marked Migrated=Display<slot> (kept, never
//                    deleted) and skipped by later loads.
constexpr const wchar_t* kDisplaySectionPrefix = L"Display";
constexpr const wchar_t* kLegacySectionPrefix  = L"Monitor";
// Section numbers at or above this are ignored so a hand-edited "Display99999"
// cannot balloon anything.
constexpr size_t kMaxSavedMonitorSections = (size_t)kMaxDisplaySlots;
// [General] IniVersion: 2 = identity-keyed [Display<slot>] sections, legacy sections marked
// (not deleted) on migration. 3 = floats written round-trip exact (FormatIniFloat): below it, every float was
// written at 4 decimals, and a grayscale point that reads back as its identity value's 4-decimal spelling is that
// identity point (RestoreLegacyIdentityPoints); from 3 on such a point is taken as written.
constexpr int kIniVersion = 3;
constexpr int kIniVersionExactFloats = 3;

// [General] DwmHookMode when the INI does not say (a first run): on for Windows 11 (build 22000 and later, the
// builds the hook's patterns are maintained for), off for Windows 10 (the hook can keep detaching there; the
// overlay is the safe engine). Every save writes the key, so this decides a fresh install only.
bool DefaultDwmHookMode();

// Today's local date as ISO "YYYY-MM-DD" (the FirstSeen / LastSeen stamps).
std::wstring TodayIsoDate();

// Free text for the INI, which stays in the system code page (DLC reads it as UTF-8, so it never becomes
// UTF-16): printable ASCII as is, anything else as "u8:" + UTF-8 with %XX escapes. Decode leaves text
// it did not write unchanged.
std::wstring EncodeIniText(const std::wstring& text);
std::wstring DecodeIniText(const std::wstring& stored);

// Sorted, unique numeric suffixes of sections named "<prefix><digits>" — the prefix is
// matched case-insensitively (the profile API is case-insensitive, so "[display3]" IS
// section Display3); digit strings with a leading zero are skipped with a log line
// ("Display007" is not the section the canonical name "Display7" addresses).
std::vector<int> EnumerateSavedSectionIndices(const wchar_t* prefix, const wchar_t* iniPath);

// One display's per-monitor keys (LUT paths, corrections, Windows tone map, MHC) — the
// identity keys and slot/legacy bookkeeping are handled by the pool functions.
// Missing keys fall back to defaults.
void LoadMonitorSettings(const wchar_t* section, MonitorSettings& ms, const wchar_t* iniPath);
void SaveMonitorSettings(const wchar_t* section, const MonitorSettings& ms, const wchar_t* iniPath);

// Every saved display: [Display<slot>] entries (identity + slot set) followed by
// unclaimed [Monitor<N>] entries (legacyIndex set, no identity).
void LoadMonitorSettingsPool(std::vector<MonitorSettings>& pool, const wchar_t* iniPath);

// Save all settings to INI file: general keys, then every known display (live and
// parked) under its [Display<slot>] section; a legacy section adopted since the last save
// is marked Migrated=Display<slot> (kept on disk, skipped by later loads).
void SaveSettings();
// Atomically delete `section` (if non-null) and save all current settings in one locked batch.
// Returns true iff the updated INI was flushed cleanly to disk.
bool SaveSettingsDeletingSection(const wchar_t* section);

// [UI] DlcCharts: the DLC tab's chart picks and chart options, as the interface encodes them (GUI thread).
extern std::wstring g_uiDlcCharts;

// Load all settings from INI file, then attach each live monitor's entry
// (g_gui.monitorSettings, one per g_gui.monitors) by identity; the rest of the
// saved displays stay in g_gui.parkedSettings. Returns false when some live display could
// not be identified yet — the caller arms the identity retry (MONITOR_IDENTITY_TIMER_ID).
bool LoadSettings();

// Tonemap curve enum conversion
const wchar_t* TonemapCurveToString(TonemapCurve curve);
TonemapCurve StringToTonemapCurve(const wchar_t* str);

// Whitelist string parsing (exposed for testing)
void ParseWhitelistString(const std::wstring& raw, std::vector<std::wstring>& out);
// The whitelist as one INI-safe line: entries split on , ; and line breaks, trimmed, empties
// dropped, joined with ", " (case and .exe kept as typed).
std::wstring NormalizeWhitelistRaw(const std::wstring& raw);

// Parse g_gammaWhitelistRaw into g_gammaWhitelist vector
void ParseGammaWhitelist();

// Parse g_vrrWhitelistRaw into g_vrrWhitelist vector
void ParseVrrWhitelist();
