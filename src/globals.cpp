// DesktopLUT - globals.cpp
// Global variable definitions

#include "globals.h"

// ============================================================================
// D3D Device and Resources (shared across all monitors)
// ============================================================================

ID3D11Device* g_device = nullptr;
ID3D11DeviceContext* g_context = nullptr;
ID3D11VertexShader* g_vs = nullptr;
ID3D11PixelShader* g_ps = nullptr;
ID3D11ComputeShader* g_peakDetectCS = nullptr;
ID3D11ComputeShader* g_peakSmoothCS = nullptr;
ID3D11Buffer* g_peakCB = nullptr;
ID3D11ComputeShader* g_analysisCS = nullptr;
ID3D11Buffer* g_analysisCB = nullptr;
ID3D11SamplerState* g_samplerPoint = nullptr;
ID3D11SamplerState* g_samplerLinear = nullptr;
ID3D11SamplerState* g_samplerWrap = nullptr;
ID3D11Buffer* g_constantBuffer = nullptr;

// DirectComposition device (shared)
IDCompositionDevice* g_dcompDevice = nullptr;

// Blue noise texture (shared)
ID3D11Texture2D* g_blueNoiseTexture = nullptr;
ID3D11ShaderResourceView* g_blueNoiseSRV = nullptr;

// Desktop gamma LUT (shared) - precomputed sRGB→2.2 correction curve
ID3D11Texture2D* g_desktopGammaTexture = nullptr;
ID3D11ShaderResourceView* g_desktopGammaSRV = nullptr;

// PQ transfer function LUTs (shared) - replace all pow() in HDR pixel shader
ID3D11Texture2D* g_pqOetfTexture = nullptr;
ID3D11ShaderResourceView* g_pqOetfSRV = nullptr;
ID3D11Texture2D* g_pqEotfTexture = nullptr;
ID3D11ShaderResourceView* g_pqEotfSRV = nullptr;

// SDR transfer function LUTs (shared) - replace all pow() in SDR pixel shader
ID3D11Texture2D* g_srgbOetfTexture = nullptr;
ID3D11ShaderResourceView* g_srgbOetfSRV = nullptr;
ID3D11Texture2D* g_srgbEotfTexture = nullptr;
ID3D11ShaderResourceView* g_srgbEotfSRV = nullptr;
ID3D11Texture2D* g_wbGammaTexture = nullptr;
ID3D11ShaderResourceView* g_wbGammaSRV = nullptr;
ID3D11Texture2D* g_mhcPreviewLutTex = nullptr;
ID3D11ShaderResourceView* g_mhcPreviewLutSRV = nullptr;

// ============================================================================
// Monitor State
// ============================================================================

std::vector<MonitorContext> g_monitors;
std::mutex g_monitorsMutex; // Protects g_monitors STRUCTURE (push_back/clear). The
                            // processing/render thread is the sole mutator and reads it
                            // lock-free in the steady-state render loop; other threads
                            // (GUI, whitelist, z-order reassert, analysis hotkey) must
                            // hold this while iterating to avoid realloc/clear UB.

// ============================================================================
// Atomic Control Flags
// ============================================================================

std::atomic<bool> g_desktopGammaMode{ false };   // Effective gamma state (may be overridden by whitelist)
std::atomic<bool> g_tetrahedralInterp{ true };   // Default: tetrahedral (matches the DWM hook; trilinear opt-in)
std::atomic<bool> g_hdrDither{ true };           // HDR output dither after the LUT (shared/hdr_dither.h); off = A/B
std::atomic<bool> g_running{ true };            // Main loop control
std::atomic<bool> g_forceReinit{ false };       // Force reinit on next frame
std::atomic<bool> g_forceMhcReapply{ false };  // Force MHC profile reapply on next reinit (sleep/wake, TDR)
std::atomic<bool> g_forceTopmostReassert{ false }; // Force TOPMOST reassert on next frame
std::atomic<bool> g_selfReassertInProgress{ false }; // Guard: suppress WM_WINDOWPOSCHANGING during our own reasserts
std::atomic<bool> g_logPeakDetection{ false };  // Debug: log detected peak nits to console
std::atomic<bool> g_consoleEnabled{ false };   // Show console window (GUI mode only, default off)
std::atomic<bool> g_showFrameTiming{ false };  // Show frame timing in analysis overlay (default off)
std::atomic<bool> g_showMotionBar{ false };    // Show motion bar for judder detection (default off)
std::atomic<bool> g_overlayAutoSleep{ false };  // true = overlay has nothing to do, windows hidden
std::atomic<bool> g_shaderCorrectionsActive{ false };  // true = shader applying corrections (not just LUT)
std::atomic<bool> g_nonAnalysisCorrectionsActive{ false };  // Cached for analysis-only thread (avoids iterating monitorSettings)
// Process-lifetime auto-reset events, never closed: set from several threads at any time (a
// per-run create/close let a SetEvent race the CloseHandle and signal a recycled handle).
HANDLE g_overlayWakeEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);   // auto-sleep wake
HANDLE g_topmostEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);       // TOPMOST reassert needed
std::atomic<bool> g_framePacerEnabled{ true };  // Enable predictive frame pacer (default: true)
std::atomic<bool> g_framePacerSpinWait{ true }; // Enable spin-wait phase (default: true)
std::atomic<bool> g_frameBufferEnabled{ true };  // Enable auto frame buffer (default: on)
std::atomic<bool> g_framePacerLogEnabled{ false }; // Log frame pacer stats to CSV (default: off)
std::atomic<int> g_frameBufferIdleMs{ 3000 };  // Idle timeout before buffer engages (default: 3s)
std::atomic<bool> g_dwmHookMode{ false };      // DWM hook mode (set by LoadSettings; a first run's default: DefaultDwmHookMode)
std::atomic<bool> g_dwmHookSelectiveIFlip{ false }; // Opt-in selective iFlip / G-SYNC VRR (default off: preserves legacy behavior)
std::atomic<bool> g_dwmHookSelectiveMpo{ false };   // Experimental opt-in selective MPO (requires selective iFlip)
std::atomic<bool> g_dwmHookSdrGamma22{ false };     // Opt-in per-surface SDR 2.2 gamma in HDR (BoostSDRLuminance)
std::atomic<bool> g_sdrGammaHotkeyPaused{ false };  // Runtime-only: user paused per-surface SDR 2.2 via hotkey / UI toggle
std::atomic<bool> g_dwmHookAcmWideResidual{ false }; // Opt-in ACM SDR wide-gamut residual preservation
std::atomic<bool> g_dwmHookBt2390ChromaScale{ false }; // Opt-in BT.2390 ICtCp chroma attenuation
std::atomic<bool> g_hwLutSinkEnabled{ false };      // Opt-in experimental vendor HW 3D LUT sinks (ADLX / IGCL)
std::atomic<float> g_dwmHookDebandStrength{ 0.0f }; // Opt-in FP16 deband strength (0..1; 0 = off)
std::atomic<float> g_dwmHookWarmthKelvin{ 6500.0f }; // Opt-in CAT16 circadian warmth CCT (6500K = identity/off)
std::atomic<int> g_dwmHookAnalysisMode{ 0 };        // Opt-in in-DWM analysis (0=off, 1=heatmap, 2=gamut, 3=zebra)
std::atomic<bool> g_appShuttingDown{ false };
std::atomic<bool> g_deferredDestroyRequested{ false };
std::atomic<int> g_previewForceMonitor{ -1 };
std::atomic<bool> g_sessionEnding{ false };
std::atomic<bool> g_calibrationControlEnabled{ false };  // DLC calibration IPC server arm (default: off — normal DesktopLUT exposes nothing)
int g_dwmHookWatchdogRetries = 0;              // Consecutive re-injection failures (GUI thread only)
DwmHookStability g_dwmHookStability;           // The hook's give-up rules (GUI thread only)
std::wstring g_dwmHookStartError;              // Why the last hook-mode start could not inject (GUI thread only)
std::atomic<bool> g_hookBeaconActive{false};   // Identity-beacon session running (GUI thread drives it)
std::atomic<uint32_t> g_hookBeaconGeneration{0};
int g_dwmHookConfigResends = 0;                // Extra shared-config resends after a topology/mode change (GUI thread only)
std::atomic<bool> g_analysisOnlyMode{ false }; // Lightweight analysis-only thread running (no overlay)
std::atomic<unsigned> g_analysisThreadGen{ 0 }; // Analysis-only thread generation (zombie guard, see globals.h)
std::atomic<int> g_analysisThreadAlive{ 0 };   // Count of analysis-only threads currently executing

// ============================================================================
// Hotkey Settings
// ============================================================================

std::atomic<bool> g_hotkeyGammaEnabled{ true };    // Enable Win+Shift+G hotkey
std::atomic<bool> g_hotkeyHdrEnabled{ true };      // Enable Win+Shift+H hotkey
std::atomic<bool> g_hotkeyAnalysisEnabled{ true }; // Enable Win+Shift+X hotkey
std::atomic<char> g_hotkeyGammaKey{ 'G' };         // Key for gamma toggle
std::atomic<char> g_hotkeyHdrKey{ 'Z' };           // Key for HDR toggle
std::atomic<char> g_hotkeyAnalysisKey{ 'X' };      // Key for analysis toggle
std::atomic<bool> g_hotkeyFaldEnabled{ false };    // Enable Win+Shift+F hotkey (opt-in)
std::atomic<char> g_hotkeyFaldKey{ 'F' };          // Key for the FALD A/B toggle
std::atomic<bool> g_startMinimized{ false };       // Start minimized to tray
std::wstring g_dlcFolder;                          // [UI] DlcFolder (GUI thread)
std::wstring g_dlcFolderLast;                      // [UI] DlcFolderLast (GUI thread)
int g_uiTheme = 0;                                 // [UI] Theme (GUI thread)
int g_recalReminderDays = 90;                      // [UI] RecalReminderDays (GUI thread)

// ============================================================================
// Gamma Whitelist
// ============================================================================

std::atomic<bool> g_userDesktopGammaMode{ false };      // User's preference (checkbox state)
std::vector<std::wstring> g_gammaWhitelist;            // Parsed exe names (lowercase)
std::wstring g_gammaWhitelistRaw;                      // Raw comma-separated string
std::atomic<bool> g_gammaWhitelistActive{ false };     // A whitelisted process is running
std::wstring g_gammaWhitelistMatch;                    // Name of matched process (for OSD)
std::atomic<bool> g_gammaWhitelistThreadRunning{ false }; // Control flag for whitelist polling thread
std::atomic<bool> g_gammaWhitelistUserOverride{ false };  // User manually toggled while whitelist was active
std::wstring g_gammaWhitelistOverrideProcess;             // Process name when user overrode (lowercase)

// ============================================================================
// VRR Whitelist
// ============================================================================

std::atomic<bool> g_vrrWhitelistEnabled{ false };        // Feature disabled by default
std::vector<std::wstring> g_vrrWhitelist;                // Parsed exe names (lowercase)
std::wstring g_vrrWhitelistRaw;                          // Raw comma-separated string
std::atomic<bool> g_vrrWhitelistActive{ false };         // A whitelisted process is running (overlay hidden)
std::wstring g_vrrWhitelistMatch;                        // Name of matched process
std::mutex g_vrrWhitelistMutex;                          // Protects g_vrrWhitelist, g_vrrWhitelistMatch

// ============================================================================
// Thread Synchronization
// ============================================================================

std::mutex g_gammaWhitelistMutex;  // Protects g_gammaWhitelist, g_gammaWhitelistMatch, g_gammaWhitelistOverrideProcess
std::mutex g_colorCorrectionMutex;
std::mutex g_monitorSettingsMutex; // Protects g_gui.monitorSettings (MHC profileName/enabled fields)
std::mutex g_mhcMaintenanceMutex;  // Startup MHC maintenance vs automatic re-bakes (see globals.h)
std::vector<PendingColorCorrection> g_pendingColorCorrections;
std::atomic<bool> g_hasPendingColorCorrections{ false };

// ============================================================================
// Global Window Handles
// ============================================================================

std::atomic<HWND> g_mainHwnd{ nullptr };
HWND g_osdHwnd = nullptr;
std::atomic<HWND> g_analysisHwnd{ nullptr };
std::atomic<bool> g_analysisEnabled{ false };
std::atomic<bool> g_resetPacerStats{ false };

// ============================================================================
// Single Instance Mutex
// ============================================================================

HANDLE g_singleInstanceMutex = nullptr;

// ============================================================================
// Tearing Support
// ============================================================================

std::atomic<bool> g_tearingSupported{ false };

// ============================================================================
// Watchdog Timer
// ============================================================================

AtomicTimePoint g_lastSuccessfulFrame;

// ============================================================================
// Display Power State
// ============================================================================

std::atomic<bool> g_displayOff{ false };     // Display power is off - skip recovery attempts, wait for wake signal
std::atomic<bool> g_sessionLocked{ false };  // Session locked/disconnected (separate from display power)
std::atomic<bool> g_compClockOccluded{ false };  // Frame pacer only: compositor clock OCCLUDED
std::atomic<uint64_t> g_renderLoopHeartbeat{ 0 };  // Render-loop iterations (GUI-side hang check)
std::atomic<bool> g_analysisMeasureReset{ false };
std::atomic<bool> g_renderLoopStarted{ false };   // Current render thread is past init (preview barrier)

// ============================================================================
// MHC Edit Dialog State
// ============================================================================

std::atomic<bool> g_mhcEditDialogOpen{ false };

// ============================================================================
// GUI State
// ============================================================================

GUIState g_gui;

// ============================================================================
// Grayscale Editor
// ============================================================================

