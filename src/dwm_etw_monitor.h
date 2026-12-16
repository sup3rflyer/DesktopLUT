// DesktopLUT - dwm_etw_monitor.h
// Opt-in real-time ETW present-mode monitor (Microsoft-Windows-DxgKrnl Present keyword 0x08000000 only)
// paired with DwmHook.dll's per-slot seqlock telemetry section (DwmHookTelemetryBlock).
//
// Positively detects when a monitor with active hook work (3D LUT, tone map, FALD, MHC) is presenting
// via Independent Flip / MPO direct scanout while DwmHook.dll's Present hook is NOT advancing.
//
// Strictly opt-in (never auto-started during normal 24/7 operation) and degrades cleanly if the kernel
// ETW session table is full or the process is unelevated.

#pragma once

#include <cstdint>
#include <string>
#include <vector>
#include "../shared/dwm_hook_config.h"

enum class DwmPresentMode : uint32_t {
    Unknown = 0,
    Composed = 1,            // DWM composed flip/copy (hook can process)
    IndependentFlip = 2,     // Hardware Independent Flip (DxgKrnl Event 266 — bypasses DWM Present)
    MpoDirect = 3,           // Hardware secondary MPO plane (DxgKrnl Event 252/259 LayerIndex > 0)
    HardwareProtected = 4,   // PlayReady/DRM protected surface (intentionally skipped)
};

struct EtwSourceFlipStats {
    uint64_t adapterKey = 0;       // Kernel pDxgAdapter pointer when present (0 for events without adapter ptr)
    uint32_t vidPnSourceId = 0;
    uint64_t composedFlips = 0;    // Primary layer 0 flips / PresentHistory redirected flips
    uint64_t directFlips = 0;      // Explicit IndependentFlip (Event 266)
    uint64_t mpoFlips = 0;         // Secondary MPO plane flips (Event 252/259 with LayerIndex > 0 && Enabled != 0)
    uint64_t mmioFlips = 0;        // Raw MMIOFlip (Event 116)
    uint32_t lastComposedTickMs = 0;
    uint32_t lastDirectTickMs = 0;
    uint32_t lastMpoTickMs = 0;
};

struct DwmEtwSnapshot {
    bool available = false;        // ETW session successfully started and provider enabled
    bool running = false;          // Consumer thread currently active
    uint64_t totalEvents = 0;      // Total matching DxgKrnl Present events processed
    uint64_t presentHistoryEvents = 0; // PresentHistory / PresentHistoryDetailed (171/215)
    std::vector<EtwSourceFlipStats> sources;
};

struct DwmBypassVerdict {
    bool active = false;           // Presentation activity seen recently on this source
    bool bypassSuspected = false;  // IndependentFlip/MPO active while hook Present count stalled
    DwmPresentMode mode = DwmPresentMode::Unknown;
    std::string detail;
};

// Pure event parser (exposed for unit tests — feeds TDH-verified Windows 11 DxgKrnl payloads directly).
enum class DwmEtwProviderKind : uint32_t {
    Unknown = 0,
    Dxgkrnl = 1,
};
void EtwProcessEventPayload(DwmEtwProviderKind provider, uint16_t eventId,
                            const uint8_t* userData, uint16_t userDataLen,
                            uint32_t nowTickMs, DwmEtwSnapshot& state);

// Pure bypass classifier combining ETW present-mode stats and DwmHook.dll's telemetry slot.
// `hookPresentsDelta`: change in telemetry.presentCount over the observation window (`windowMs`).
DwmBypassVerdict ClassifyDwmBypass(const EtwSourceFlipStats* etwStats,
                                   const DwmHookMonitorTelemetry* telemetry,
                                   uint32_t hookPresentsDelta,
                                   bool monitorHasActiveWork,
                                   bool hookActive,
                                   uint32_t nowTickMs,
                                   uint32_t windowMs = 1500u);

// Opt-in start / stop of the background real-time ETW session (idempotent; safe across repeated cycles).
bool StartDwmEtwMonitor();
void StopDwmEtwMonitor();
// Stop any orphaned ETW session left behind by a crashed run (called by /uninstall).
void CleanupOrphanedDwmEtwSession();
DwmEtwSnapshot SnapshotDwmEtwStats();
