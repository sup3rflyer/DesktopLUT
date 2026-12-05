// DesktopLUT - displayconfig.cpp
// Display configuration utilities (MaxTML, EDID parsing, etc.)
// Sets Windows HDR peak luminance override via undocumented DisplayConfigSetDeviceInfo

#include "displayconfig.h"
#include "globals.h"
#include <iostream>
#include <wingdi.h>
#include <dxgi1_6.h>
#include <setupapi.h>
#include <devguid.h>
#include <algorithm>
#include <cmath>
#include <cctype>
#include <cstring>

#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "setupapi.lib")

// GUID for monitor device interface class
static const GUID GUID_DEVINTERFACE_MONITOR = { 0xe6f07b5f, 0xee97, 0x4a90, { 0xb0, 0x76, 0x33, 0xf5, 0x7b, 0xf4, 0xea, 0xa7 } };

// Undocumented display config device info type for setting advanced color parameters
// This is used by Windows 11's HDR calibration app internally
#define DISPLAYCONFIG_DEVICE_INFO_SET_ADVANCED_COLOR_PARAM ((DISPLAYCONFIG_DEVICE_INFO_TYPE)0xFFFFFFF0)

// Color parameters structure (matches Windows internal format)
// All chromaticity values are scaled by 10000 (e.g., 0.3127 = 3127)
// All luminance values are in nits * 10000 (e.g., 1000 nits = 10000000)
struct ColorParams {
    unsigned int RedPointX;
    unsigned int RedPointY;
    unsigned int GreenPointX;
    unsigned int GreenPointY;
    unsigned int BluePointX;
    unsigned int BluePointY;
    unsigned int WhitePointX;
    unsigned int WhitePointY;
    unsigned int MinLuminance;
    unsigned int MaxLuminance;          // MaxTML
    unsigned int MaxFullFrameLuminance; // MaxFFTML
};

// Structure for setting MaxTML via DisplayConfigSetDeviceInfo
struct DISPLAYCONFIG_SET_ADVANCED_COLOR_PARAM {
    DISPLAYCONFIG_DEVICE_INFO_HEADER header;
    ColorParams colorParams;
    char padding[4];  // Additional padding observed in Windows
};

static bool GetDisplayInfoAtPoint(POINT pt, DisplayInfo& outInfo);  // fwd decl

// A display's name for log lines: the friendly name, else the hardware id from the device path (a CRU override
// can leave the EDID name empty: "Set MaxTML ... for " named nothing), else the target id.
static std::wstring LogName(const DisplayInfo& d) {
    if (!d.name.empty()) return d.name;
    const size_t a = d.devicePath.find(L'#');
    const size_t b = a == std::wstring::npos ? a : d.devicePath.find(L'#', a + 1);
    if (b != std::wstring::npos && b > a + 1) return d.devicePath.substr(a + 1, b - a - 1);
    return L"target " + std::to_wstring(d.targetId);
}

// Query the active display paths/modes with a retry loop. The topology can change
// between GetDisplayConfigBufferSizes and QueryDisplayConfig (the latter then returns
// ERROR_INSUFFICIENT_BUFFER); MSDN prescribes re-querying sizes and retrying. This
// matters because these functions run during the exact windows (mode switches,
// transition bursts, MHC verify) when the topology is changing. On success the vectors
// are resized to the actual counts so callers can use .size().
static bool QueryActivePaths(std::vector<DISPLAYCONFIG_PATH_INFO>& paths,
                             std::vector<DISPLAYCONFIG_MODE_INFO>& modes) {
    for (int attempt = 0; attempt < 5; attempt++) {
        UINT32 pathCount = 0, modeCount = 0;
        if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &pathCount, &modeCount) != ERROR_SUCCESS)
            return false;
        paths.assign(pathCount, {});
        modes.assign(modeCount, {});
        LONG r = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &pathCount, paths.data(),
                                    &modeCount, modes.data(), nullptr);
        if (r == ERROR_SUCCESS) {
            paths.resize(pathCount);   // QueryDisplayConfig may report fewer than allocated
            modes.resize(modeCount);
            return true;
        }
        if (r != ERROR_INSUFFICIENT_BUFFER) return false;  // hard failure — don't spin
        // else: topology changed between the two calls — loop and re-query sizes
    }
    return false;
}

// Collect HMONITORs in EnumDisplayMonitors order (this is the order DesktopLUT indexes
// monitors by, in gui_layout / processing).
static BOOL CALLBACK CollectMonitorsProc(HMONITOR h, HDC, LPRECT, LPARAM lp) {
    reinterpret_cast<std::vector<HMONITOR>*>(lp)->push_back(h);
    return TRUE;
}

bool EnumerateDisplaysForMaxTml(std::vector<DisplayInfo>& displays) {
    displays.clear();

    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    if (!QueryActivePaths(paths, modes)) {
        return false;
    }

    for (size_t i = 0; i < paths.size(); i++) {
        const auto& path = paths[i];

        // Get target device name
        DISPLAYCONFIG_TARGET_DEVICE_NAME targetName = {};
        targetName.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
        targetName.header.size = sizeof(targetName);
        targetName.header.adapterId = path.targetInfo.adapterId;
        targetName.header.id = path.targetInfo.id;

        if (DisplayConfigGetDeviceInfo(&targetName.header) != ERROR_SUCCESS) {
            continue;
        }

        // Get advanced color info to check HDR capability
        DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO colorInfo = {};
        colorInfo.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO;
        colorInfo.header.size = sizeof(colorInfo);
        colorInfo.header.adapterId = path.targetInfo.adapterId;
        colorInfo.header.id = path.targetInfo.id;

        bool isHdrCapable = false;
        if (DisplayConfigGetDeviceInfo(&colorInfo.header) == ERROR_SUCCESS) {
            // Bit 0 = advanced color supported
            isHdrCapable = (colorInfo.value & 0x1) != 0;
        }

        DisplayInfo info;
        info.name = targetName.monitorFriendlyDeviceName;
        info.devicePath = targetName.monitorDevicePath;
        info.adapterId = path.targetInfo.adapterId;
        info.targetId = path.targetInfo.id;
        info.sourceId = path.sourceInfo.id;
        info.currentMaxTml = 0.0f;  // Can't easily read current value
        info.isHdrCapable = isHdrCapable;

        displays.push_back(info);
    }

    return true;
}

float GetDisplayMaxTml(const DisplayInfo& /*display*/) {
    // The official API doesn't expose max luminance in a documented way
    // Return 0 to indicate unknown
    return 0.0f;
}

bool SetDisplayPeakOverride(const DisplayInfo& display, const MonitorPrimaries& primaries, float minNits, float maxNits,
                            float maxFrameAvgNits) {
    DISPLAYCONFIG_SET_ADVANCED_COLOR_PARAM params = {};
    params.header.type = DISPLAYCONFIG_DEVICE_INFO_SET_ADVANCED_COLOR_PARAM;
    params.header.size = sizeof(params);
    params.header.adapterId = display.adapterId;
    params.header.id = display.targetId;

    // Chromaticities scaled by 10000: the display's own (its EDID) — this packet replaces what Windows reports for
    // them too — else sRGB / D65, what it always sent before.
    auto xy = [](float v) { return (unsigned int)std::lround((double)std::clamp(v, 0.0f, 1.0f) * 10000.0); };
    const bool own = primaries.valid;
    params.colorParams.RedPointX = own ? xy(primaries.Rx) : 6400;
    params.colorParams.RedPointY = own ? xy(primaries.Ry) : 3300;
    params.colorParams.GreenPointX = own ? xy(primaries.Gx) : 3000;
    params.colorParams.GreenPointY = own ? xy(primaries.Gy) : 6000;
    params.colorParams.BluePointX = own ? xy(primaries.Bx) : 1500;
    params.colorParams.BluePointY = own ? xy(primaries.By) : 600;
    params.colorParams.WhitePointX = own ? xy(primaries.Wx) : 3127;
    params.colorParams.WhitePointY = own ? xy(primaries.Wy) : 3290;
    // Luminance values (nits * 10000)
    auto nits = [](float v) { return (unsigned int)std::lround((double)std::clamp(v, 0.0f, 10000.0f) * 10000.0); };
    params.colorParams.MinLuminance = nits(minNits);
    params.colorParams.MaxLuminance = nits(maxNits);
    params.colorParams.MaxFullFrameLuminance = nits(maxFrameAvgNits);

    LONG result = DisplayConfigSetDeviceInfo(&params.header);
    if (result != ERROR_SUCCESS) {
        std::cerr << "Display peak override failed with error: " << result << std::endl;
        return false;
    }

    std::wcout << L"Windows told " << LogName(display) << L" peaks at " << maxNits << L" nits (full frame "
               << maxFrameAvgNits << L", " << (own ? L"EDID" : L"sRGB") << L" primaries)" << std::endl;
    return true;
}

static bool ReadEDIDFromRegistry(const wchar_t* targetHardwareId, std::vector<BYTE>& edidData);   // below

bool ReadEDIDForDisplay(const DisplayInfo& display, std::vector<BYTE>& edidData) {
    // The exact device instance first (twin panels of one model have distinct instance ids), the hardware id second.
    if (ReadEDIDForDevicePath(display.devicePath, edidData)) return true;
    const std::wstring hardwareId = ExtractHardwareIdFromPath(display.devicePath);
    return !hardwareId.empty() && ReadEDIDFromRegistry(hardwareId.c_str(), edidData);
}

bool GetDisplayInfoForMonitor(int monitorIndex, DisplayInfo& outInfo) {
    if (monitorIndex < 0) {
        return false;
    }

    // Preferred: correlate the DesktopLUT monitor index (EnumDisplayMonitors order) to the
    // correct display by POSITION, then match the DisplayInfo by target identity inside
    // GetDisplayInfoAtPoint. displays[monitorIndex] is unreliable — QueryDisplayConfig path
    // order need not match EnumDisplayMonitors order, and EnumerateDisplaysForMaxTml skips
    // paths whose target-name query failed (which shifts the indices). Wrong-monitor
    // targeting here would associate an MHC profile / toggle HDR on the wrong display.
    std::vector<HMONITOR> mons;
    EnumDisplayMonitors(nullptr, nullptr, CollectMonitorsProc, reinterpret_cast<LPARAM>(&mons));
    if (monitorIndex < (int)mons.size()) {
        MONITORINFO mi = { sizeof(mi) };
        if (GetMonitorInfo(mons[monitorIndex], &mi)) {
            POINT pt = { mi.rcMonitor.left, mi.rcMonitor.top };
            if (GetDisplayInfoAtPoint(pt, outInfo)) {
                return true;
            }
        }
    }

    // Fallback: legacy positional index (only as good as the order assumption, but no
    // worse than the previous behavior if the position match above could not resolve).
    std::vector<DisplayInfo> displays;
    if (!EnumerateDisplaysForMaxTml(displays)) {
        return false;
    }
    if (monitorIndex < (int)displays.size()) {
        outInfo = displays[monitorIndex];
        return true;
    }

    return false;
}

int ParseNightLightState(const unsigned char* data, size_t size) {
    if (!data || size < 19 || data[0] != 0x43 || data[1] != 0x42) return -1;   // "CB" header
    if (data[18] == 0x15) return 1;
    if (data[18] == 0x13) return 0;
    return -1;
}

int WindowsNightLightState() {
    static const wchar_t kKey[] =
        L"Software\\Microsoft\\Windows\\CurrentVersion\\CloudStore\\Store\\DefaultAccount\\Current\\"
        L"default$windows.data.bluelightreduction.bluelightreductionstate\\"
        L"windows.data.bluelightreduction.bluelightreductionstate";
    unsigned char buf[256];
    DWORD size = sizeof(buf), type = 0;
    if (RegGetValueW(HKEY_CURRENT_USER, kKey, L"Data", RRF_RT_REG_BINARY, &type, buf, &size) != ERROR_SUCCESS)
        return 0;   // never used: off
    return ParseNightLightState(buf, size);
}

bool QueryFreshOutputDesc(HMONITOR hMonitor, DXGI_OUTPUT_DESC1& outDesc) {
    IDXGIFactory1* factory = nullptr;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return false;

    bool found = false;
    IDXGIAdapter* adapter = nullptr;
    for (UINT a = 0; !found && factory->EnumAdapters(a, &adapter) != DXGI_ERROR_NOT_FOUND; a++) {
        IDXGIOutput* output = nullptr;
        for (UINT o = 0; !found && adapter->EnumOutputs(o, &output) != DXGI_ERROR_NOT_FOUND; o++) {
            DXGI_OUTPUT_DESC desc;
            output->GetDesc(&desc);
            if (desc.Monitor == hMonitor) {
                IDXGIOutput6* output6 = nullptr;
                if (SUCCEEDED(output->QueryInterface(IID_PPV_ARGS(&output6)))) {
                    if (SUCCEEDED(output6->GetDesc1(&outDesc))) {
                        found = true;
                    }
                    output6->Release();
                }
            }
            output->Release();
        }
        adapter->Release();
    }
    factory->Release();
    return found;
}

bool GetDisplayHdrState(const DisplayInfo& display, bool& outEnabled) {
    // Use fresh DXGI factory to check actual display color space.
    // DISPLAYCONFIG advancedColorEnabled is true for both HDR and ACM,
    // so we can't use it to distinguish HDR from ACM.
    // DXGI ColorSpace is G2084_P2020 only when actual HDR mode is active.

    // We need HMONITOR to match DXGI outputs - find it via display position
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    if (!QueryActivePaths(paths, modes))
        return false;

    for (size_t i = 0; i < paths.size(); i++) {
        const auto& path = paths[i];
        if (path.targetInfo.adapterId.LowPart == display.adapterId.LowPart &&
            path.targetInfo.adapterId.HighPart == display.adapterId.HighPart &&
            path.targetInfo.id == display.targetId) {
            // Found matching path - get source position to find HMONITOR
            if (path.sourceInfo.modeInfoIdx < modes.size()) {
                const auto& mode = modes[path.sourceInfo.modeInfoIdx];
                if (mode.infoType == DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE) {
                    POINT pt = { mode.sourceMode.position.x, mode.sourceMode.position.y };
                    HMONITOR hMonitor = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
                    if (hMonitor) {
                        DXGI_OUTPUT_DESC1 desc1;
                        if (QueryFreshOutputDesc(hMonitor, desc1)) {
                            outEnabled = (desc1.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
                            return true;
                        }
                    }
                }
            }
            break;
        }
    }

    // Fallback: use DISPLAYCONFIG (may be wrong with ACM)
    DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO colorInfo = {};
    colorInfo.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO;
    colorInfo.header.size = sizeof(colorInfo);
    colorInfo.header.adapterId = display.adapterId;
    colorInfo.header.id = display.targetId;

    if (DisplayConfigGetDeviceInfo(&colorInfo.header) != ERROR_SUCCESS)
        return false;

    outEnabled = (colorInfo.value & 0x2) != 0;
    return true;
}

// DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO_2 (Windows 11 24H2, SDK 10.0.26100 wingdi.h), declared locally
// with its exact layout (36 bytes) so the project builds on older SDKs; the OS answers
// ERROR_INVALID_PARAMETER for the type on builds that do not know it, which is the fallback trigger.
struct DlutAdvancedColorInfo2 {
    DISPLAYCONFIG_DEVICE_INFO_HEADER header;
    UINT32 value;                  // bit 0 advancedColorSupported, 1 advancedColorActive, 3 limitedByPolicy,
                                   // 4 hdrSupported, 5 hdrUserEnabled, 6 wcgSupported, 7 wcgUserEnabled
    DISPLAYCONFIG_COLOR_ENCODING colorEncoding;
    UINT32 bitsPerColorChannel;
    UINT32 activeColorMode;        // DISPLAYCONFIG_ADVANCED_COLOR_MODE: 0 SDR, 1 WCG (= ACM), 2 HDR
};
static const DISPLAYCONFIG_DEVICE_INFO_TYPE DLUT_DEVICE_INFO_GET_ADVANCED_COLOR_INFO_2 = (DISPLAYCONFIG_DEVICE_INFO_TYPE)15;
static_assert(sizeof(DlutAdvancedColorInfo2) == 36, "DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO_2 layout");

const char* DisplayColorModeName(DisplayColorMode mode) {
    switch (mode) {
        case DisplayColorMode::SDR:    return "SDR";
        case DisplayColorMode::AcmSdr: return "ACM_SDR";
        case DisplayColorMode::HDR:    return "HDR";
        default:                       return "UNKNOWN";
    }
}

DisplayColorModeResult ClassifyDisplayColorMode(bool dxgiHdrActive, bool dxgiFp16Sdr,
                                                bool info2Ok, unsigned int activeColorMode,
                                                bool legacyOk, bool legacyAdvancedColorEnabled) {
    DisplayColorModeResult r;
    if (dxgiHdrActive) { r.mode = DisplayColorMode::HDR; r.source = "dxgi"; return r; }   // the established HDR check
    if (info2Ok && activeColorMode <= 2u) {   // a value a future Windows adds falls through to the legacy query
        r.source = "displayconfig2";
        r.mode = (activeColorMode == 2u) ? DisplayColorMode::HDR
               : (activeColorMode == 1u) ? DisplayColorMode::AcmSdr : DisplayColorMode::SDR;
        return r;
    }
    if (legacyOk) {
        // advancedColorEnabled is true for HDR and for ACM alike; DXGI already said "not HDR".
        r.source = "displayconfig";
        r.mode = legacyAdvancedColorEnabled ? DisplayColorMode::AcmSdr : DisplayColorMode::SDR;
        return r;
    }
    r.source = "dxgi";
    r.mode = dxgiFp16Sdr ? DisplayColorMode::AcmSdr : DisplayColorMode::SDR;
    return r;
}

const char* DisplayColorEncodingName(unsigned int encoding) {
    switch (encoding) {
        case 0: return "RGB";
        case 1: return "YCBCR444";
        case 2: return "YCBCR422";
        case 3: return "YCBCR420";
        case 4: return "INTENSITY";
        default: return "UNKNOWN";
    }
}

const char* DisplayOutputTechnologyName(unsigned int technology) {
    switch (technology) {
        case 0xFFFFFFFFu: return "OTHER";
        case 0: return "HD15";
        case 1: return "SVIDEO";
        case 2: return "COMPOSITE_VIDEO";
        case 3: return "COMPONENT_VIDEO";
        case 4: return "DVI";
        case 5: return "HDMI";
        case 6: return "LVDS";
        case 8: return "D_JPN";
        case 9: return "SDI";
        case 10: return "DISPLAYPORT_EXTERNAL";
        case 11: return "DISPLAYPORT_EMBEDDED";
        case 12: return "UDI_EXTERNAL";
        case 13: return "UDI_EMBEDDED";
        case 14: return "SDTVDONGLE";
        case 15: return "MIRACAST";
        case 16: return "INDIRECT_WIRED";
        case 17: return "INDIRECT_VIRTUAL";
        case 18: return "DISPLAYPORT_USB_TUNNEL";
        case 0x80000000u: return "INTERNAL";
        default: return "UNKNOWN";
    }
}

DisplayLinkFormat QueryDisplayLinkFormat(const DisplayInfo& display) {
    DisplayLinkFormat f;
    DlutAdvancedColorInfo2 info2 = {};
    info2.header.type = DLUT_DEVICE_INFO_GET_ADVANCED_COLOR_INFO_2;
    info2.header.size = sizeof(info2);
    info2.header.adapterId = display.adapterId;
    info2.header.id = display.targetId;
    if (DisplayConfigGetDeviceInfo(&info2.header) == ERROR_SUCCESS) {
        f.ok = true;
        f.bitsPerColorChannel = info2.bitsPerColorChannel;
        f.colorEncoding = (unsigned int)info2.colorEncoding;
        f.source = "displayconfig2";
    } else {
        DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO ci = {};
        ci.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO;
        ci.header.size = sizeof(ci);
        ci.header.adapterId = display.adapterId;
        ci.header.id = display.targetId;
        if (DisplayConfigGetDeviceInfo(&ci.header) == ERROR_SUCCESS) {
            f.ok = true;
            f.bitsPerColorChannel = ci.bitsPerColorChannel;
            f.colorEncoding = (unsigned int)ci.colorEncoding;
            f.source = "displayconfig";
        }
    }
    DISPLAYCONFIG_TARGET_DEVICE_NAME tn = {};
    tn.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
    tn.header.size = sizeof(tn);
    tn.header.adapterId = display.adapterId;
    tn.header.id = display.targetId;
    if (DisplayConfigGetDeviceInfo(&tn.header) == ERROR_SUCCESS) {
        f.haveOutputTechnology = true;
        f.outputTechnology = (unsigned int)tn.outputTechnology;
    }
    return f;
}

DisplayColorModeResult QueryDisplayColorMode(const DisplayInfo& display, bool dxgiHdrActive, bool dxgiFp16Sdr) {
    DlutAdvancedColorInfo2 info2 = {};
    info2.header.type = DLUT_DEVICE_INFO_GET_ADVANCED_COLOR_INFO_2;
    info2.header.size = sizeof(info2);
    info2.header.adapterId = display.adapterId;
    info2.header.id = display.targetId;
    bool info2Ok = (DisplayConfigGetDeviceInfo(&info2.header) == ERROR_SUCCESS);
    bool legacyOk = false, legacyEnabled = false;
    if (!info2Ok || info2.activeColorMode > 2u) {
        DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO ci = {};
        ci.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO;
        ci.header.size = sizeof(ci);
        ci.header.adapterId = display.adapterId;
        ci.header.id = display.targetId;
        legacyOk = (DisplayConfigGetDeviceInfo(&ci.header) == ERROR_SUCCESS);
        legacyEnabled = legacyOk && (ci.value & 0x2) != 0;   // bit 1 = advancedColorEnabled
    }
    return ClassifyDisplayColorMode(dxgiHdrActive, dxgiFp16Sdr, info2Ok, info2.activeColorMode, legacyOk, legacyEnabled);
}

bool QuerySdrWhiteLevelNits(const DisplayInfo& display, float& outNits) {
    // Per TARGET (adapterId + target id), like the other advanced-colour queries.
    DISPLAYCONFIG_SDR_WHITE_LEVEL sw = {};
    sw.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL;
    sw.header.size = sizeof(sw);
    sw.header.adapterId = display.adapterId;
    sw.header.id = display.targetId;
    if (DisplayConfigGetDeviceInfo(&sw.header) != ERROR_SUCCESS) return false;
    float nits = SdrWhiteLevelToNits(sw.SDRWhiteLevel);
    if (!IsValidSdrWhiteNits(nits)) return false;
    outNits = nits;
    return true;
}

bool ResolveDisplayInfoForHMonitor(HMONITOR hMonitor, DisplayInfo& outInfo) {
    if (GetDisplayInfoForHMonitor(hMonitor, outInfo)) return true;
    // The GDI-name match needs the source-name query; mid-modeset it can transiently fail.
    MONITORINFO mi = { sizeof(mi) };
    if (!hMonitor || !GetMonitorInfo(hMonitor, &mi)) return false;
    POINT pt = { mi.rcMonitor.left, mi.rcMonitor.top };
    return GetDisplayInfoAtPoint(pt, outInfo);
}

bool QuerySdrWhiteNitsForHMonitor(HMONITOR hMonitor, float& outNits) {
    DisplayInfo info;
    return ResolveDisplayInfoForHMonitor(hMonitor, info) && QuerySdrWhiteLevelNits(info, outNits);
}

bool DisplayModeAllowsHdr(const DisplayColorModeResult& mode) {
    const bool info2 = std::strcmp(mode.source, "displayconfig2") == 0;
    const bool legacy = std::strcmp(mode.source, "displayconfig") == 0;
    if ((info2 || legacy) && mode.mode == DisplayColorMode::SDR) return false;   // advanced colour off
    if (info2 && mode.mode == DisplayColorMode::AcmSdr) return false;            // 24H2+: WCG / ACM, not HDR
    return true;
}

bool QueryDisplayRefreshRate(const DisplayInfo& display, UINT32& numerator, UINT32& denominator) {
    numerator = denominator = 0;
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    if (!QueryActivePaths(paths, modes)) return false;
    for (const auto& path : paths) {
        if (path.targetInfo.id != display.targetId || path.targetInfo.adapterId.LowPart != display.adapterId.LowPart ||
            path.targetInfo.adapterId.HighPart != display.adapterId.HighPart)
            continue;
        const UINT32 ti = path.targetInfo.modeInfoIdx;
        if (ti != DISPLAYCONFIG_PATH_MODE_IDX_INVALID && ti < modes.size() &&
            modes[ti].infoType == DISPLAYCONFIG_MODE_INFO_TYPE_TARGET) {
            const DISPLAYCONFIG_RATIONAL v = modes[ti].targetMode.targetVideoSignalInfo.vSyncFreq;
            if (v.Numerator && v.Denominator) {
                numerator = v.Numerator;
                denominator = v.Denominator;
                return true;
            }
        }
        if (path.targetInfo.refreshRate.Numerator && path.targetInfo.refreshRate.Denominator) {
            numerator = path.targetInfo.refreshRate.Numerator;
            denominator = path.targetInfo.refreshRate.Denominator;
            return true;
        }
        return false;
    }
    return false;
}

bool IsDisplayInHdrMode(const DisplayInfo& display, HMONITOR hMonitor) {
    if (!DisplayModeAllowsHdr(QueryDisplayColorMode(display, /*dxgiHdrActive=*/false))) return false;
    DXGI_OUTPUT_DESC1 desc;
    return QueryFreshOutputDesc(hMonitor, desc) && desc.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
}

bool SetDisplayHdrState(const DisplayInfo& display, bool enable) {
    DISPLAYCONFIG_SET_ADVANCED_COLOR_STATE colorState = {};
    colorState.header.type = DISPLAYCONFIG_DEVICE_INFO_SET_ADVANCED_COLOR_STATE;
    colorState.header.size = sizeof(colorState);
    colorState.header.adapterId = display.adapterId;
    colorState.header.id = display.targetId;
    colorState.enableAdvancedColor = enable ? 1 : 0;

    LONG result = DisplayConfigSetDeviceInfo(&colorState.header);
    if (result != ERROR_SUCCESS) {
        std::cerr << "SetDisplayHdrState failed with error: " << result << std::endl;
        return false;
    }

    std::wcout << L"HDR " << (enable ? L"enabled" : L"disabled") << L" on " << LogName(display) << std::endl;
    return true;
}

// Get DisplayInfo for the monitor containing a specific point
static bool GetDisplayInfoAtPoint(POINT pt, DisplayInfo& outInfo) {
    HMONITOR hMonitor = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
    if (!hMonitor) return false;

    // Get monitor position to match with display enumeration
    MONITORINFO mi = { sizeof(mi) };
    if (!GetMonitorInfo(hMonitor, &mi)) return false;

    // Enumerate displays
    std::vector<DisplayInfo> displays;
    if (!EnumerateDisplaysForMaxTml(displays)) return false;

    // Match by finding the display at this position
    // We need to query each path's source mode to get position
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    if (!QueryActivePaths(paths, modes)) {
        return false;
    }

    for (size_t i = 0; i < paths.size(); i++) {
        const auto& path = paths[i];

        // Find the source mode for this path to get position
        if (path.sourceInfo.modeInfoIdx < modes.size()) {
            const auto& mode = modes[path.sourceInfo.modeInfoIdx];
            if (mode.infoType == DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE) {
                POINTL pos = mode.sourceMode.position;
                // Check if monitor rect matches this source position
                if (mi.rcMonitor.left == pos.x && mi.rcMonitor.top == pos.y) {
                    // Match the DisplayInfo by target identity (adapterId+targetId), NOT by
                    // the parallel index i — EnumerateDisplaysForMaxTml skips paths whose
                    // target-name query failed, so displays[i] is not aligned with paths[i].
                    for (const auto& d : displays) {
                        if (d.adapterId.LowPart == path.targetInfo.adapterId.LowPart &&
                            d.adapterId.HighPart == path.targetInfo.adapterId.HighPart &&
                            d.targetId == path.targetInfo.id) {
                            outInfo = d;
                            return true;
                        }
                    }
                }
            }
        }
    }

    return false;
}

bool ToggleHdrOnFocusedMonitor() {
    POINT targetPoint = {};
    bool foundPoint = false;

    // Try to get the foreground window first
    HWND hwndFocus = GetForegroundWindow();
    if (hwndFocus) {
        RECT rect;
        if (GetWindowRect(hwndFocus, &rect)) {
            targetPoint.x = (rect.left + rect.right) / 2;
            targetPoint.y = (rect.top + rect.bottom) / 2;
            foundPoint = true;
        }
    }

    // Fallback to mouse cursor position
    if (!foundPoint) {
        if (GetCursorPos(&targetPoint)) {
            foundPoint = true;
            std::cout << "Using mouse cursor position for HDR toggle" << std::endl;
        }
    }

    if (!foundPoint) {
        std::cerr << "Could not determine target monitor" << std::endl;
        return false;
    }

    // Get display info for this monitor
    DisplayInfo display;
    if (!GetDisplayInfoAtPoint(targetPoint, display)) {
        std::cerr << "Could not find display info for target monitor" << std::endl;
        return false;
    }

    // Check if HDR capable
    if (!display.isHdrCapable) {
        std::wcerr << L"Monitor '" << display.name << L"' does not support HDR" << std::endl;
        return false;
    }

    // Get current state and toggle
    bool currentState = false;
    if (!GetDisplayHdrState(display, currentState)) {
        std::cerr << "Could not get current HDR state" << std::endl;
        return false;
    }

    return SetDisplayHdrState(display, !currentState);
}

MonitorPrimaries GetMonitorPrimaries(int monitorIndex) {
    MonitorPrimaries result = {};

    // Create DXGI factory
    IDXGIFactory6* factory = nullptr;
    HRESULT hr = CreateDXGIFactory1(__uuidof(IDXGIFactory6), (void**)&factory);
    if (FAILED(hr) || !factory) {
        std::cerr << "Failed to create DXGI factory for primaries detection" << std::endl;
        return result;
    }

    // Get the HMONITOR for the requested index
    if (monitorIndex < 0 || monitorIndex >= (int)g_gui.monitors.size()) {
        factory->Release();
        return result;
    }
    HMONITOR targetMonitor = g_gui.monitors[monitorIndex];

    // Enumerate adapters and outputs to find matching monitor
    IDXGIAdapter1* adapter = nullptr;
    for (UINT adapterIdx = 0; factory->EnumAdapters1(adapterIdx, &adapter) != DXGI_ERROR_NOT_FOUND; adapterIdx++) {
        IDXGIOutput* output = nullptr;
        for (UINT outputIdx = 0; adapter->EnumOutputs(outputIdx, &output) != DXGI_ERROR_NOT_FOUND; outputIdx++) {
            DXGI_OUTPUT_DESC desc;
            if (SUCCEEDED(output->GetDesc(&desc))) {
                if (desc.Monitor == targetMonitor) {
                    // Found the output, try to get IDXGIOutput6 for extended info
                    IDXGIOutput6* output6 = nullptr;
                    if (SUCCEEDED(output->QueryInterface(__uuidof(IDXGIOutput6), (void**)&output6))) {
                        DXGI_OUTPUT_DESC1 desc1;
                        if (SUCCEEDED(output6->GetDesc1(&desc1))) {
                            // DXGI_OUTPUT_DESC1 stores primaries as FLOAT arrays [x, y]
                            result.Rx = desc1.RedPrimary[0];
                            result.Ry = desc1.RedPrimary[1];
                            result.Gx = desc1.GreenPrimary[0];
                            result.Gy = desc1.GreenPrimary[1];
                            result.Bx = desc1.BluePrimary[0];
                            result.By = desc1.BluePrimary[1];
                            result.Wx = desc1.WhitePoint[0];
                            result.Wy = desc1.WhitePoint[1];
                            result.valid = true;

                            std::cout << "Detected primaries for monitor " << monitorIndex << ":" << std::endl;
                            std::cout << "  R(" << result.Rx << ", " << result.Ry << ")" << std::endl;
                            std::cout << "  G(" << result.Gx << ", " << result.Gy << ")" << std::endl;
                            std::cout << "  B(" << result.Bx << ", " << result.By << ")" << std::endl;
                            std::cout << "  W(" << result.Wx << ", " << result.Wy << ")" << std::endl;
                        }
                        output6->Release();
                    }
                    output->Release();
                    adapter->Release();
                    factory->Release();
                    return result;
                }
            }
            output->Release();
        }
        adapter->Release();
    }

    factory->Release();
    std::cerr << "Could not find DXGI output for monitor " << monitorIndex << std::endl;
    return result;
}

// ============================================================================
// EDID-based Primaries Detection
// ============================================================================

bool ParseEDIDHdrLuminance(const BYTE* edid, size_t edidSize, EdidHdrLuminance& out) {
    out = EdidHdrLuminance();
    static const BYTE edidHeader[] = { 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00 };
    if (!edid || edidSize < 256 || memcmp(edid, edidHeader, 8) != 0) return false;
    // CTA-861.3 code values: max / max frame-average luminance = 50 * 2^(CV/32) cd/m2, min = max * (CV/255)^2 / 100.
    auto luminance = [](BYTE cv) { return 50.0f * std::pow(2.0f, (float)cv / 32.0f); };
    for (size_t b = 128; b + 128 <= edidSize; b += 128) {
        const BYTE* ext = edid + b;
        if (ext[0] != 0x02) continue;                 // a CTA-861 extension
        const size_t end = ext[2];                    // the data block collection runs from byte 4 up to the timings
        if (end <= 4 || end > 127) continue;
        for (size_t i = 4; i < end;) {
            const BYTE tag = (BYTE)(ext[i] >> 5);
            const size_t len = ext[i] & 0x1F;         // payload bytes after this header
            if (i + 1 + len > end) break;             // malformed: never read past the collection
            if (tag == 7 && len >= 3 && ext[i + 1] == 0x06) {   // extended tag 6: HDR Static Metadata Data Block
                const BYTE* p = ext + i + 2;          // EOTFs, descriptors, then the optional luminance bytes
                const size_t n = len - 1;
                if (n >= 3 && p[2]) out.maxNits = luminance(p[2]);
                if (n >= 4 && p[3]) out.maxFrameAvgNits = luminance(p[3]);
                if (n >= 5 && out.maxNits > 0.0f) out.minNits = out.maxNits * std::pow((float)p[4] / 255.0f, 2.0f) / 100.0f;
                return out.maxNits > 0.0f;
            }
            i += 1 + len;
        }
    }
    return false;
}

// Parse chromaticity coordinates from EDID bytes 25-34
// EDID encodes each coordinate as a 10-bit value: 8 MSBs in one byte, 2 LSBs packed with others
// The value represents a CIE 1931 xy coordinate as a binary fraction (value / 1024)
bool ParseEDIDChromaticity(const BYTE* edid, size_t edidSize, MonitorPrimaries& primaries) {
    if (edidSize < 35) {
        return false;  // Need at least 35 bytes for chromaticity data
    }

    // Verify EDID header (bytes 0-7 should be 00 FF FF FF FF FF FF 00)
    static const BYTE edidHeader[] = { 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00 };
    if (memcmp(edid, edidHeader, 8) != 0) {
        return false;  // Not a valid EDID
    }

    // Byte 25: Red/Green LSBs
    //   Bits 7-6: Red X LSBs
    //   Bits 5-4: Red Y LSBs
    //   Bits 3-2: Green X LSBs
    //   Bits 1-0: Green Y LSBs
    // Byte 26: Blue/White LSBs
    //   Bits 7-6: Blue X LSBs
    //   Bits 5-4: Blue Y LSBs
    //   Bits 3-2: White X LSBs
    //   Bits 1-0: White Y LSBs
    // Bytes 27-34: MSBs (8 bits each) for Rx, Ry, Gx, Gy, Bx, By, Wx, Wy

    BYTE rgLsb = edid[25];
    BYTE bwLsb = edid[26];

    // Extract 10-bit values and convert to float (divide by 1024)
    auto extract = [](BYTE msb, BYTE lsb2bit) -> float {
        int value = (msb << 2) | lsb2bit;
        return value / 1024.0f;
    };

    primaries.Rx = extract(edid[27], (rgLsb >> 6) & 0x03);
    primaries.Ry = extract(edid[28], (rgLsb >> 4) & 0x03);
    primaries.Gx = extract(edid[29], (rgLsb >> 2) & 0x03);
    primaries.Gy = extract(edid[30], (rgLsb >> 0) & 0x03);
    primaries.Bx = extract(edid[31], (bwLsb >> 6) & 0x03);
    primaries.By = extract(edid[32], (bwLsb >> 4) & 0x03);
    primaries.Wx = extract(edid[33], (bwLsb >> 2) & 0x03);
    primaries.Wy = extract(edid[34], (bwLsb >> 0) & 0x03);
    primaries.valid = true;

    return true;
}

static std::wstring ToLowerW(std::wstring s) {
    std::transform(s.begin(), s.end(), s.begin(), ::towlower);
    return s;
}

static size_t FindDisplayPrefixCaseInsensitive(const std::wstring& devicePath) {
    const std::wstring lower = ToLowerW(devicePath);
    return lower.find(L"display#");
}

// Extract the device instance ID from a monitor device path
// Device path format: \\?\DISPLAY#<HardwareID>#<InstanceID>#{GUID}
// Example: \\?\DISPLAY#DELA1EE#5&2a3b4c5d&0&UID12345#{e6f07b5f-ee97-4a90-b076-33f57bf4eaa7}
// We extract "DELA1EE" (the hardware ID / EDID manufacturer+product code)
std::wstring ExtractHardwareIdFromPath(const std::wstring& devicePath) {
    // Find "DISPLAY#" (case-insensitive) and extract the next segment
    size_t displayPos = FindDisplayPrefixCaseInsensitive(devicePath);
    if (displayPos == std::wstring::npos) {
        return L"";
    }

    size_t startPos = displayPos + 8;  // Skip "DISPLAY#"
    size_t endPos = devicePath.find(L'#', startPos);
    if (endPos == std::wstring::npos) {
        return L"";
    }

    return devicePath.substr(startPos, endPos - startPos);
}

std::wstring DeviceInstanceIdFromPath(const std::wstring& devicePath) {
    // \\?\DISPLAY#GSM84CD#5&14ca04b&2&UID4352#{e6f07b5f-...}  ->  DISPLAY\GSM84CD\5&14ca04b&2&UID4352
    size_t displayPos = FindDisplayPrefixCaseInsensitive(devicePath);
    if (displayPos == std::wstring::npos) return L"";
    size_t hwStart = displayPos + 8;
    size_t hwEnd = devicePath.find(L'#', hwStart);
    if (hwEnd == std::wstring::npos || hwEnd == hwStart) return L"";
    size_t instStart = hwEnd + 1;
    size_t instEnd = devicePath.find(L'#', instStart);
    if (instEnd == std::wstring::npos) instEnd = devicePath.size();
    if (instEnd == instStart) return L"";
    return L"DISPLAY\\" + devicePath.substr(hwStart, hwEnd - hwStart)
         + L"\\" + devicePath.substr(instStart, instEnd - instStart);
}

// Read the EDID (registry, via SetupAPI) of the first present monitor device whose
// instance id satisfies `matches`. Instance ID format: DISPLAY\<HardwareID>\<UID>,
// e.g. DISPLAY\DELA1EE\5&2a3b4c5d&0&UID12345.
template <typename Pred>
static bool ReadEDIDMatching(Pred matches, std::vector<BYTE>& edidData) {
    HDEVINFO devInfo = SetupDiGetClassDevsW(&GUID_DEVINTERFACE_MONITOR, nullptr, nullptr,
                                             DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (devInfo == INVALID_HANDLE_VALUE) {
        std::cerr << "SetupDiGetClassDevs failed: " << GetLastError() << std::endl;
        return false;
    }

    bool found = false;
    SP_DEVINFO_DATA devInfoData = {};
    devInfoData.cbSize = sizeof(SP_DEVINFO_DATA);

    for (DWORD i = 0; SetupDiEnumDeviceInfo(devInfo, i, &devInfoData); i++) {
        wchar_t instanceId[256] = {};
        if (!SetupDiGetDeviceInstanceIdW(devInfo, &devInfoData, instanceId, 256, nullptr)) {
            continue;
        }
        if (!matches(std::wstring(instanceId))) continue;

        // Found matching device - open registry key for EDID
        HKEY hKey = SetupDiOpenDevRegKey(devInfo, &devInfoData, DICS_FLAG_GLOBAL, 0, DIREG_DEV, KEY_READ);
        if (hKey == INVALID_HANDLE_VALUE) {
            std::cerr << "SetupDiOpenDevRegKey failed: " << GetLastError() << std::endl;
            continue;
        }

        // Query EDID data size
        DWORD edidSize = 0;
        DWORD regType = 0;
        LONG result = RegQueryValueExW(hKey, L"EDID", nullptr, &regType, nullptr, &edidSize);
        if (result == ERROR_SUCCESS && regType == REG_BINARY && edidSize >= 128) {
            edidData.resize(edidSize);
            result = RegQueryValueExW(hKey, L"EDID", nullptr, nullptr, edidData.data(), &edidSize);
            if (result == ERROR_SUCCESS) {
                found = true;
            }
        }

        RegCloseKey(hKey);

        if (found) {
            break;
        }
    }

    SetupDiDestroyDeviceInfoList(devInfo);
    return found;
}

// EDID of the first present monitor with this hardware id (EDID manufacturer + product
// code). Ambiguous for twin panels — prefer ReadEDIDForDevicePath when a path is known.
static bool ReadEDIDFromRegistry(const wchar_t* targetHardwareId, std::vector<BYTE>& edidData) {
    std::wstring targetLower = ToLowerW(targetHardwareId);
    return ReadEDIDMatching([&](const std::wstring& instanceId) {
        size_t firstSlash = instanceId.find(L'\\');
        if (firstSlash == std::wstring::npos) return false;
        size_t secondSlash = instanceId.find(L'\\', firstSlash + 1);
        if (secondSlash == std::wstring::npos) secondSlash = instanceId.length();
        return ToLowerW(instanceId.substr(firstSlash + 1, secondSlash - firstSlash - 1)) == targetLower;
    }, edidData);
}

bool ReadEDIDForDevicePath(const std::wstring& devicePath, std::vector<BYTE>& edidData) {
    std::wstring wanted = ToLowerW(DeviceInstanceIdFromPath(devicePath));
    if (wanted.empty()) return false;
    return ReadEDIDMatching([&](const std::wstring& instanceId) {
        return ToLowerW(instanceId) == wanted;
    }, edidData);
}

MonitorPrimaries GetMonitorPrimariesFromEDID(int monitorIndex) {
    MonitorPrimaries result = {};

    // Get DisplayInfo for this monitor to get the device path
    DisplayInfo displayInfo;
    if (!GetDisplayInfoForMonitor(monitorIndex, displayInfo)) {
        std::cerr << "Could not get display info for monitor " << monitorIndex << std::endl;
        return result;
    }

    // Extract hardware ID from device path
    std::wstring hardwareId = ExtractHardwareIdFromPath(displayInfo.devicePath);
    if (hardwareId.empty()) {
        std::cerr << "Could not extract hardware ID from device path" << std::endl;
        return result;
    }

    // Read EDID from registry: the exact device instance first (twin panels of one model
    // have distinct instance ids), the hardware id as a fallback.
    std::vector<BYTE> edidData;
    if (!ReadEDIDForDevicePath(displayInfo.devicePath, edidData)) {
        std::wcout << L"Looking for EDID with hardware ID: " << hardwareId << std::endl;
        if (!ReadEDIDFromRegistry(hardwareId.c_str(), edidData)) {
            std::cerr << "Could not read EDID from registry" << std::endl;
            return result;
        }
    }

    std::cout << "Found EDID data: " << edidData.size() << " bytes" << std::endl;

    // Parse chromaticity from EDID
    if (!ParseEDIDChromaticity(edidData.data(), edidData.size(), result)) {
        std::cerr << "Failed to parse EDID chromaticity data" << std::endl;
        return result;
    }

    std::cout << "EDID primaries for monitor " << monitorIndex << " (" ;
    std::wcout << displayInfo.name;
    std::cout << "):" << std::endl;
    std::cout << "  R(" << result.Rx << ", " << result.Ry << ")" << std::endl;
    std::cout << "  G(" << result.Gx << ", " << result.Gy << ")" << std::endl;
    std::cout << "  B(" << result.Bx << ", " << result.By << ")" << std::endl;
    std::cout << "  W(" << result.Wx << ", " << result.Wy << ")" << std::endl;

    return result;
}

// ============================================================================
// Display identity (settings keyed by physical display, not enumeration index)
// ============================================================================

uint32_t ParseEDIDIdSerialNumber(const BYTE* edid, size_t edidSize) {
    if (!edid || edidSize < 128) return 0;
    static const BYTE kHeader[8] = { 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00 };
    if (memcmp(edid, kHeader, 8) != 0) return 0;
    // ID serial number, bytes 12-15 little-endian. Zero means "not provided".
    return (uint32_t)edid[12] | ((uint32_t)edid[13] << 8)
         | ((uint32_t)edid[14] << 16) | ((uint32_t)edid[15] << 24);
}

bool ParseEDIDSerial(const BYTE* edid, size_t edidSize, std::wstring& outSerial) {
    outSerial.clear();
    if (!edid || edidSize < 128) return false;
    static const BYTE kHeader[8] = { 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00 };
    if (memcmp(edid, kHeader, 8) != 0) return false;

    // Monitor descriptor blocks: 4 x 18 bytes at 54, 72, 90, 108. A descriptor whose
    // first three bytes are zero is a monitor descriptor; byte 3 is its tag, 0xFF = serial.
    // The 13 payload bytes (5..17) are ASCII, terminated by 0x0A and padded with spaces.
    for (size_t off = 54; off + 18 <= 126; off += 18) {
        const BYTE* d = edid + off;
        if (d[0] != 0 || d[1] != 0 || d[2] != 0 || d[3] != 0xFF) continue;
        std::wstring s;
        for (int k = 5; k < 18; k++) {
            if (d[k] == 0x0A || d[k] == 0x00) break;
            if (d[k] < 0x20 || d[k] > 0x7E) continue;  // never emit control/non-ASCII bytes
            s.push_back((wchar_t)d[k]);
        }
        while (!s.empty() && s.back() == L' ') s.pop_back();
        size_t lead = s.find_first_not_of(L' ');
        if (lead != std::wstring::npos && lead > 0) s.erase(0, lead);
        if (!s.empty()) { outSerial = s; return true; }
    }

    const uint32_t idSerial = ParseEDIDIdSerialNumber(edid, edidSize);
    if (idSerial != 0) {
        outSerial = std::to_wstring(idSerial);
        return true;
    }
    return false;
}

bool GetDisplayInfoForHMonitor(HMONITOR hMonitor, DisplayInfo& outInfo) {
    if (!hMonitor) return false;
    MONITORINFOEXW mi;
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(hMonitor, &mi)) return false;
    std::wstring gdiName = ToLowerW(mi.szDevice);   // \\.\DISPLAYn
    if (gdiName.empty()) return false;

    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    if (!QueryActivePaths(paths, modes)) return false;

    for (const auto& path : paths) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME sourceName = {};
        sourceName.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        sourceName.header.size = sizeof(sourceName);
        sourceName.header.adapterId = path.sourceInfo.adapterId;
        sourceName.header.id = path.sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&sourceName.header) != ERROR_SUCCESS) continue;
        if (ToLowerW(sourceName.viewGdiDeviceName) != gdiName) continue;

        DISPLAYCONFIG_TARGET_DEVICE_NAME targetName = {};
        targetName.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
        targetName.header.size = sizeof(targetName);
        targetName.header.adapterId = path.targetInfo.adapterId;
        targetName.header.id = path.targetInfo.id;
        if (DisplayConfigGetDeviceInfo(&targetName.header) != ERROR_SUCCESS) return false;

        DISPLAYCONFIG_GET_ADVANCED_COLOR_INFO colorInfo = {};
        colorInfo.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_ADVANCED_COLOR_INFO;
        colorInfo.header.size = sizeof(colorInfo);
        colorInfo.header.adapterId = path.targetInfo.adapterId;
        colorInfo.header.id = path.targetInfo.id;
        bool isHdrCapable = false;
        if (DisplayConfigGetDeviceInfo(&colorInfo.header) == ERROR_SUCCESS) {
            isHdrCapable = (colorInfo.value & 0x1) != 0;
        }

        outInfo = DisplayInfo{};
        outInfo.name = targetName.monitorFriendlyDeviceName;
        outInfo.devicePath = targetName.monitorDevicePath;
        outInfo.adapterId = path.targetInfo.adapterId;
        outInfo.targetId = path.targetInfo.id;
        outInfo.sourceId = path.sourceInfo.id;
        outInfo.isHdrCapable = isHdrCapable;
        return !outInfo.devicePath.empty();
    }
    return false;
}

bool QueryDisplayIdentity(HMONITOR hMonitor, DisplayIdentity& outIdentity) {
    outIdentity = DisplayIdentity{};

    // Exact GDI-source-name match only. During a modeset the source-name query can fail
    // transiently; the caller then treats the display as unidentified and retries
    // (MONITOR_IDENTITY_TIMER_ID, armed at startup too) — a position guess here could
    // hit the wrong path when two paths share an origin (the clone step of a topology
    // change) and stamp the wrong identity onto a display's settings.
    DisplayInfo info;
    if (!GetDisplayInfoForHMonitor(hMonitor, info)) return false;

    outIdentity.devicePath = info.devicePath;
    outIdentity.friendlyName = info.name;

    std::wstring hardwareId = ExtractHardwareIdFromPath(info.devicePath);
    std::vector<BYTE> edid;
    std::wstring serial;
    if (!hardwareId.empty() && ReadEDIDForDevicePath(info.devicePath, edid)) {
        ParseEDIDSerial(edid.data(), edid.size(), serial);
        const uint32_t idSerial = ParseEDIDIdSerialNumber(edid.data(), edid.size());
        if (idSerial != 0) outIdentity.edidIdSerial = std::to_wstring(idSerial);
    }
    if (!hardwareId.empty()) {
        outIdentity.edidId = serial.empty() ? hardwareId : hardwareId + L"-" + serial;
    }
    return true;
}
