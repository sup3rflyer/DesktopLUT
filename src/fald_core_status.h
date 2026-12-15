// The core layer's rate-cap governor status (shared/fald_core_governor.h) for the interface, the Events log and the pipe,
// from both render paths: the overlay's render thread publishes per monitor (FaldCoreGovPublish, src/fald.h); in hook
// mode the DLL writes it into its status section (dwm_hook_config.h DwmHookFaldStatus::core) and the host reads it by
// position.
#pragma once
#include "../shared/fald_core_governor.h"
#include <windows.h>
#include "../shared/dwm_hook_config.h"   // DwmHookFaldRefusal
#include "../shared/fald_panel.h"        // FaldPanelParams (FaldPanelFileSummary)
#include <cstdint>
#include <string>

struct FaldCoreGovReport {
    bool known = false;                        // a status exists (the layer ran)
    FaldCoreGovState state = FaldCoreGovState::Off;
    double p90Ms = 0.0, budgetMs = 0.0, refreshMs = 0.0, spacingMs = 0.0, contentMs = 0.0;
    uint32_t generation = 0;
    // the layer's variant / rule in that path (dwm_hook_config.h DwmHookFaldCoreExtra): the conv pass's sub-offsets per
    // thread in use (0 = unknown), its auto-tune's state (shared/fald_conv_tune.h), the always-on core's mode applied
    uint32_t convSo = 0, convTune = 0, coreMode = 0;
    bool coreOn = false;
    // why the layer refuses to run in that path (DwmHookFaldRefusal: 0 = none, or a writer that predates the field) and
    // the twin-context concurrent borrow drops it saw since its last build (0..7, saturated)
    uint32_t refusal = 0;
    uint32_t twinDrops = 0;
};

// The pipe's code for a refusal (state.get fald_core_governor.refusal / layers fald_refusal): "none", "no_file",
// "bad_file", "lattice_mismatch", "twin_routing_unconfirmed", "build_failed", "legacy_sdr" ("unknown" past them).
const char* FaldRefusalCode(uint32_t refusal);
// The interface's caps line for a refusal (the FALD panel's GPU row), e.g. L"PANEL FILE MISSING"; empty for none.
std::wstring FaldRefusalSummary(uint32_t refusal);
// One sentence for its tooltip: what is wrong and what fixes it; empty for none.
std::wstring FaldRefusalExplain(uint32_t refusal);

// The host's own check of a panel file for one mode and one display, the same checks the render paths make before
// they build (src/fald.cpp / dwm_hook/hook_fald.cpp): DWM_HOOK_FALD_REFUSAL_NONE, _NO_FILE (empty path, or no file
// there), _BAD_FILE (unreadable, not a FALD panel file, or its transfer does not belong to the mode: PQ <-> HDR,
// gamma <-> SDR under ACM) or _LATTICE (the lattice does not fit a width x height frame; skipped when either is <= 0).
// Reads and parses the whole file (tables included): never per frame. `why` (optional) gets one line for a status
// message, the parser's own error included. `summary` (optional) gets FaldPanelFileSummary of the file whenever it
// parsed (also when the mode or the lattice refuses it; empty when it did not parse): one load, no second read.
uint32_t FaldPanelFileRefusal(const std::wstring& path, bool hdr, int width, int height, std::wstring* why = nullptr,
                              std::wstring* summary = nullptr);
// What a parsed panel file holds, for the interface (pure; tested): the zone grid, the transfer it was fitted in,
// the zone statistic and the optional terms it carries, e.g. L"48x48 zones · HDR (PQ) · context · boost" or
// L"32x18 zones · SDR (gamma 2.20) · area · colour pedestal". FLD1-FLD4 = "area", FLD5 = "context".
std::wstring FaldPanelFileSummary(const FaldPanelParams& p);
// The cheap half of that check (no table read; safe on the pipe thread and under the settings lock): NO_FILE for an
// empty path or no file there, BAD_FILE when the header is not a FALD panel file's or its transfer is the other
// mode's, else NONE. A corrupt table or a lattice that does not fit is left to the render path's report.
uint32_t FaldPanelFileRefusalQuick(const std::wstring& path, bool hdr);
// The display's frame in pixels (GetMonitorInfo rcMonitor, the size the overlay's and the hook's back buffers have).
bool FaldMonitorFrameSize(HMONITOR hmon, int& width, int& height);

// The status of live monitor `monitorIndex` (its HMONITOR `hmon`) in a mode: hook mode = the DLL's section, by the
// monitor's desktop position; else the overlay's. Any thread (the caller resolves hmon where g_gui.monitors is safe).
bool FaldCoreGovReportFor(int monitorIndex, HMONITOR hmon, bool hdr, FaldCoreGovReport& out);
// Hook mode: an Events line for each status change the DLL reported since the last call (GUI thread; the hook watchdog's
// tick). The overlay posts its own from the render thread.
void FaldCoreGovPollHookEvents();
// The Events line for a status change (title + detail), terse: the monitor goes in the line's DISPLAY column, the
// detail is the mode ("HDR") and, when capped, the p90 / budget and the spacing.
// Capped is a CONDITION (notify::PostCondition, source "fald", key kFaldRateCapKey): Running ("full rate resumed") and
// Forced ("GPU budget forced off") resolve it, so the footer stops showing a cap that is over.
void FaldCoreGovPostEvent(int monitorIndex, bool hdr, const FaldCoreGovReport& r);
inline constexpr const wchar_t* kFaldRateCapKey = L"rate-cap";
// The live layers stopped (StopProcessing): every governor stops with them, so every standing rate-cap warning is
// resolved, and the hook poll forgets what it posted (a governor still capped after the next start is announced
// again, like the overlay's, whose governor starts afresh). Any thread.
void FaldCoreGovLayersStopped();
// One line for the UI note's tooltip.
std::wstring FaldCoreGovExplain(const FaldCoreGovReport& r);
