// DesktopLUT - src/dwm_diagnostics.h
// Read-only Mixed-Hz / HAGS / Compositor Clock / DWM Hook diagnostic advisor.
// Never modifies the registry, displays, or DWM state. Exposes a pure AnalyzeDwmDiagnostics() core for unit tests
// and CollectDwmDiagnostics() for live state.get reporting.
#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

struct DwmDiagMonitor {
    std::string name;
    int left = 0;
    int top = 0;
    int width = 0;
    int height = 0;
    double refreshHz = 0.0;
    uint32_t refreshNum = 0;
    uint32_t refreshDen = 0;
    bool isPrimary = false;
    bool isHdr = false;
    bool hookBypassSuspected = false;
};

struct DwmDiagnosticInput {
    // Registry values (-1 = unset / unreadable)
    int hwSchMode = -1;                 // HKLM\...\GraphicsDrivers\HwSchMode (2 = HAGS on, 1 = off)
    int compositorClockPolicy = -1;     // HKLM\...\Dwm\CompositorClockPolicy (1/unset = fastest, 0 = primary)
    int parallelModePolicy = -1;        // HKLM\...\Dwm\ParallelModePolicy
    int regOverlayTestMode = -1;        // HKLM\...\Dwm\OverlayTestMode
    int regDisableIndependentFlip = -1; // HKLM\...\Dwm\DisableIndependentFlip

    // DesktopLUT live state
    bool hookModeEnabled = false;
    bool hookActive = false;
    bool selectiveIFlipEnabled = false;
    bool sdrGammaSplicedThisDwm = false;
    bool hwLutSinkEnabled = false;

    std::vector<DwmDiagMonitor> monitors;
};

struct DwmDiagnosticItem {
    std::string severity;        // "info" | "warn"
    std::string code;            // stable machine-readable key
    std::string summary;         // concise human summary
    std::string recommendation;  // concrete actionable advice
};

struct DwmDiagnosticReport {
    DwmDiagnosticInput input;
    double minRefreshHz = 0.0;
    double maxRefreshHz = 0.0;
    bool mixedRefreshRates = false;
    bool nonIntegerRefreshRatio = false;
    std::vector<DwmDiagnosticItem> items;
};

// Pure offline analyzer (deterministic, zero Win32 calls; unit tested).
DwmDiagnosticReport AnalyzeDwmDiagnostics(const DwmDiagnosticInput& in);

// Live read-only collector for state.get / UI diagnostics.
// Optional `bypassPositions` lists desktop (left, top) origins where live telemetry+ETW suspects hook bypass.
DwmDiagnosticReport CollectDwmDiagnostics(const std::vector<std::pair<int, int>>* bypassPositions = nullptr);
